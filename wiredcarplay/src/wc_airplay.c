#define _GNU_SOURCE
#include "wc_airplay.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <inttypes.h>
#include <time.h>

#include "mbedtls/sha1.h"
#include "mbedtls/sha512.h"
#include "mbedtls/hkdf.h"
#include "mbedtls/ecdh.h"
#include "mbedtls/ecp.h"
#include "mbedtls/aes.h"
#include "mbedtls/chachapoly.h"
#include "mbedtls/md.h"

static const uint8_t ANNEXB_SC[4] = { 0x00, 0x00, 0x00, 0x01 };
static const uint8_t H264_AUD[6]  = { 0x00, 0x00, 0x00, 0x01, 0x09, 0xF0 };

#define MAX_VIDEO_FRAME (4 * 1024 * 1024)

/* Stable ids for the CarPlay display & HID devices. iOS identifies HID devices by a short hex id. */
static const char *UUID_DISPLAY = "e5f7a68d-7b0f-4305-984b-974f677a150b";
static const char *UUID_TOUCH   = "2a2a2a2a";
static const char *UUID_KNOB    = "2a2a2a2b";
static const char *UUID_MEDIA   = "2a2a2a2c";
static const char *UUID_PHONE   = "2a2a2a2d";

/* Two-finger touch screen, 12-byte report: 2 x [contact id, tip, x16 LE, y16 LE] (x/y maximum filled in at run time) */
#define HID_FINGER(xl, xh, yl, yh) \
    0x05, 0x0D, 0x09, 0x22, 0xA1, 0x02, \
    0x09, 0x38, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02, \
    0x15, 0x00, 0x25, 0x01, 0x09, 0x33, 0x75, 0x01, 0x95, 0x01, 0x81, 0x02, \
    0x95, 0x07, 0x81, 0x03, \
    0x05, 0x01, 0x26, (xl), (xh), 0x09, 0x30, 0x75, 0x10, 0x95, 0x01, 0x81, 0x02, \
    0x26, (yl), (yh), 0x09, 0x31, 0x81, 0x02, 0xC0
#define HID_TOUCH_DESC_LEN (6 + 2 * 51 + 1)
static size_t build_touch_desc(uint8_t out[HID_TOUCH_DESC_LEN], int w, int h)
{
    uint8_t xl = (uint8_t)(w & 0xFF), xh = (uint8_t)((w >> 8) & 0xFF);
    uint8_t yl = (uint8_t)(h & 0xFF), yh = (uint8_t)((h >> 8) & 0xFF);
    const uint8_t d[] = {
        0x05, 0x0D, 0x09, 0x04, 0xA1, 0x01,
        HID_FINGER(xl, xh, yl, yh),
        HID_FINGER(xl, xh, yl, yh),
        0xC0
    };
    typedef char touch_desc_len_check[(sizeof d == HID_TOUCH_DESC_LEN) ? 1 : -1];
    (void)sizeof(touch_desc_len_check);
    memcpy(out, d, sizeof d);
    return sizeof d;
}

/* Knob, 4-byte report: [select 0x01 | home 0x02 | back 0x04, x, y, wheel] */
static const uint8_t HID_KNOB_DESC[] = {
    0x05, 0x01, 0x09, 0x08, 0xA1, 0x01,
    0x05, 0x09, 0x09, 0x01, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x01, 0x81, 0x02,
    0x05, 0x0C, 0x0A, 0x23, 0x02, 0x0A, 0x24, 0x02, 0x95, 0x02, 0x81, 0x02, 0x95, 0x05, 0x81, 0x01,
    0x05, 0x01, 0x09, 0x01, 0xA1, 0x00, 0x09, 0x30, 0x09, 0x31, 0x15, 0x81, 0x25, 0x7F,
    0x75, 0x08, 0x95, 0x02, 0x81, 0x02, 0xC0,
    0x09, 0x38, 0x15, 0x81, 0x25, 0x7F, 0x75, 0x08, 0x95, 0x01, 0x81, 0x06,
    0xC0
};

/* Media keys, 1-byte report: index 1 play, 2 pause, 3 play/pause, 4 next, 5 previous; 0 = released */
static const uint8_t HID_MEDIA_DESC[] = {
    0x05, 0x0C, 0x09, 0x01, 0xA1, 0x01, 0x15, 0x00, 0x25, 0x06,
    0x05, 0x0C, 0x0A, 0x00, 0x00, 0x0A, 0xB0, 0x00, 0x0A, 0xB1, 0x00, 0x0A, 0xCD, 0x00,
    0x0A, 0xB5, 0x00, 0x0A, 0xB6, 0x00, 0x0A, 0x9E, 0x02,
    0x75, 0x08, 0x95, 0x01, 0x81, 0x00, 0xC0
};

/* Telephony keys (declared like other receivers do; nothing sends them yet) */
static const uint8_t HID_PHONE_DESC[] = {
    0x05, 0x0B, 0x09, 0x07, 0xA1, 0x01, 0x15, 0x00, 0x25, 0x11,
    0x05, 0x0B, 0x09, 0x00, 0x09, 0x20, 0x09, 0x21, 0x09, 0x26, 0x09, 0x2F,
    0x09, 0xB0, 0x09, 0xB1, 0x09, 0xB2, 0x09, 0xB3, 0x09, 0xB4, 0x09, 0xB5, 0x09, 0xB6,
    0x09, 0xB7, 0x09, 0xB8, 0x09, 0xB9, 0x09, 0xBA, 0x09, 0xBB,
    0x05, 0x07, 0x09, 0x2A, 0x75, 0x08, 0x95, 0x01, 0x81, 0x00, 0xC0
};

/* ---------- Compact, Bounds-Checked Apple Binary Plist (bplist00) Parser ---------- */
typedef struct {
    const uint8_t *buf;
    size_t len;
    uint8_t off_sz;
    uint8_t ref_sz;
    uint64_t num_objs;
    uint64_t top_obj;
    uint64_t off_tbl;
} bp_t;

static uint64_t bp_rd_be(const uint8_t *p, size_t n)
{
    uint64_t v = 0;
    for (size_t i = 0; i < n; i++) v = (v << 8) | p[i];
    return v;
}

static int bp_init(bp_t *bp, const uint8_t *buf, size_t len)
{
    memset(bp, 0, sizeof *bp);
    if (!buf || len < 40 || memcmp(buf, "bplist00", 8) != 0) return -1;
    const uint8_t *tr = buf + len - 32;
    bp->buf = buf;
    bp->len = len;
    bp->off_sz = tr[6];
    bp->ref_sz = tr[7];
    bp->num_objs = bp_rd_be(tr + 8, 8);
    bp->top_obj  = bp_rd_be(tr + 16, 8);
    bp->off_tbl  = bp_rd_be(tr + 24, 8);
    if (bp->off_sz == 0 || bp->off_sz > 8 || bp->ref_sz == 0 || bp->ref_sz > 8) return -1;
    if (bp->num_objs == 0 || bp->num_objs > 4096 || bp->top_obj >= bp->num_objs) return -1;
    if (bp->off_tbl < 8 || bp->off_tbl >= len - 32) return -1;
    if (bp->num_objs > (len - 32 - bp->off_tbl) / bp->off_sz) return -1;
    return 0;
}

static int bp_obj_off(const bp_t *bp, uint64_t idx, size_t *off_out)
{
    if (idx >= bp->num_objs) return -1;
    size_t pos = (size_t)bp->off_tbl + (size_t)idx * bp->off_sz;
    if (pos + bp->off_sz > bp->len - 32) return -1;
    uint64_t o = bp_rd_be(bp->buf + pos, bp->off_sz);
    if (o < 8 || o >= bp->off_tbl) return -1;
    *off_out = (size_t)o;
    return 0;
}

static int bp_read_count(const bp_t *bp, size_t pos, uint8_t low, uint64_t *cnt_out, size_t *next_pos)
{
    if (low != 0x0F) { *cnt_out = low; *next_pos = pos; return 0; }
    if (pos >= bp->off_tbl) return -1;
    uint8_t m = bp->buf[pos++];
    if ((m & 0xF0) != 0x10) return -1;
    size_t n = (size_t)1U << (m & 0x0F);
    if (n > 8 || pos + n > bp->off_tbl) return -1;
    *cnt_out = bp_rd_be(bp->buf + pos, n);
    *next_pos = pos + n;
    return 0;
}

static int bp_get_uint(const bp_t *bp, uint64_t idx, uint64_t *val_out)
{
    size_t pos = 0;
    if (bp_obj_off(bp, idx, &pos) != 0) return -1;
    uint8_t m = bp->buf[pos++];
    if ((m & 0xF0) != 0x10) return -1;
    size_t n = (size_t)1U << (m & 0x0F);
    if (n > 16 || pos + n > bp->off_tbl) return -1;
    if (n == 16) {
        if (bp_rd_be(bp->buf + pos, 8) != 0) return -1;
        pos += 8; n = 8;
    }
    *val_out = bp_rd_be(bp->buf + pos, n);
    return 0;
}

static int bp_get_data(const bp_t *bp, uint64_t idx, const uint8_t **ptr_out, size_t *len_out)
{
    size_t pos = 0;
    if (bp_obj_off(bp, idx, &pos) != 0) return -1;
    uint8_t m = bp->buf[pos++];
    if ((m & 0xF0) != 0x40) return -1;
    uint64_t cnt = 0;
    if (bp_read_count(bp, pos, m & 0x0F, &cnt, &pos) != 0) return -1;
    if (cnt > bp->off_tbl - pos) return -1;
    *ptr_out = bp->buf + pos;
    *len_out = (size_t)cnt;
    return 0;
}

static int bp_get_str(const bp_t *bp, uint64_t idx, char *out, size_t cap)
{
    size_t pos = 0;
    if (bp_obj_off(bp, idx, &pos) != 0) return -1;
    uint8_t m = bp->buf[pos++];
    uint8_t hi = m & 0xF0;
    uint64_t cnt = 0;
    if (bp_read_count(bp, pos, m & 0x0F, &cnt, &pos) != 0) return -1;
    if (hi == 0x50) {
        if (cnt > bp->off_tbl - pos) return -1;
        size_t cp = (cnt < cap - 1) ? (size_t)cnt : (cap - 1);
        memcpy(out, bp->buf + pos, cp); out[cp] = 0;
        return 0;
    }
    if (hi == 0x60) {
        if (cnt > (bp->off_tbl - pos) / 2) return -1;
        size_t cp = (cnt < cap - 1) ? (size_t)cnt : (cap - 1);
        for (size_t i = 0; i < cp; i++) out[i] = (char)bp->buf[pos + i * 2 + 1];
        out[cp] = 0;
        return 0;
    }
    return -1;
}

static int bp_str_eq(const bp_t *bp, uint64_t idx, const char *want)
{
    char tmp[128];
    return (bp_get_str(bp, idx, tmp, sizeof tmp) == 0 && strcmp(tmp, want) == 0);
}

static int bp_dict_find(const bp_t *bp, uint64_t dict_idx, const char *key, uint64_t *val_idx_out)
{
    size_t pos = 0;
    if (bp_obj_off(bp, dict_idx, &pos) != 0) return -1;
    uint8_t m = bp->buf[pos++];
    if ((m & 0xF0) != 0xD0) return -1;
    uint64_t cnt = 0;
    if (bp_read_count(bp, pos, m & 0x0F, &cnt, &pos) != 0) return -1;
    if (cnt > 256 || cnt * 2 * bp->ref_sz > bp->off_tbl - pos) return -1;
    size_t vals_pos = pos + (size_t)cnt * bp->ref_sz;
    for (uint64_t i = 0; i < cnt; i++) {
        uint64_t kidx = bp_rd_be(bp->buf + pos + (size_t)i * bp->ref_sz, bp->ref_sz);
        if (bp_str_eq(bp, kidx, key)) {
            uint64_t vidx = bp_rd_be(bp->buf + vals_pos + (size_t)i * bp->ref_sz, bp->ref_sz);
            if (vidx >= bp->num_objs) return -1;
            *val_idx_out = vidx;
            return 0;
        }
    }
    return -1;
}

static int bp_array_info(const bp_t *bp, uint64_t arr_idx, size_t *elems_pos, uint64_t *cnt_out)
{
    size_t pos = 0;
    if (bp_obj_off(bp, arr_idx, &pos) != 0) return -1;
    uint8_t m = bp->buf[pos++];
    if ((m & 0xF0) != 0xA0) return -1;
    uint64_t cnt = 0;
    if (bp_read_count(bp, pos, m & 0x0F, &cnt, &pos) != 0) return -1;
    if (cnt > 64 || cnt * bp->ref_sz > bp->off_tbl - pos) return -1;
    *elems_pos = pos;
    *cnt_out = cnt;
    return 0;
}

static int bp_key_allowlisted(const char *k)
{
    if (!k || !k[0]) return 0;
    static const char *const allow[] = {
        "type", "audioType", "entity", "owner", "reason",
        "resourceID", "appStateID", "transferType", "transferPriority",
        "speechMode", "mode", "command", "state", "permanentEntity"
    };
    for (size_t i = 0; i < sizeof(allow) / sizeof(allow[0]); i++) {
        if (strcmp(k, allow[i]) == 0) return 1;
    }
    return 0;
}

static void bp_append(char *out, size_t cap, size_t *pos, const char *s)
{
    if (!out || !pos || *pos + 1 >= cap) return;
    size_t n = strlen(s);
    size_t avail = cap - 1 - *pos;
    if (n > avail) n = avail;
    memcpy(out + *pos, s, n);
    *pos += n;
    out[*pos] = 0;
}

static void bp_dump_rec(const bp_t *bp, uint64_t idx, const char *key_ctx, int depth,
                        char *out, size_t cap, size_t *pos)
{
    if (*pos + 16 >= cap) { bp_append(out, cap, pos, "..."); return; }
    if (depth > 4) { bp_append(out, cap, pos, "<depth>"); return; }
    size_t p = 0;
    if (bp_obj_off(bp, idx, &p) != 0) { bp_append(out, cap, pos, "?"); return; }
    uint8_t m = bp->buf[p++];
    uint8_t hi = m & 0xF0;
    char tmp[96];

    if (m == 0x00) { bp_append(out, cap, pos, "null"); return; }
    if (m == 0x08) { bp_append(out, cap, pos, "false"); return; }
    if (m == 0x09) { bp_append(out, cap, pos, "true"); return; }
    if (hi == 0x10) {
        uint64_t v = 0;
        if (bp_get_uint(bp, idx, &v) == 0) {
            snprintf(tmp, sizeof tmp, "%" PRIu64, v);
            bp_append(out, cap, pos, tmp);
        } else {
            bp_append(out, cap, pos, "int?");
        }
        return;
    }
    if (hi == 0x20) { bp_append(out, cap, pos, "real"); return; }
    if (hi == 0x40) {
        const uint8_t *d = NULL; size_t dl = 0;
        if (bp_get_data(bp, idx, &d, &dl) == 0) {
            snprintf(tmp, sizeof tmp, "data(%u)", (unsigned)dl);
            bp_append(out, cap, pos, tmp);
        } else {
            bp_append(out, cap, pos, "data?");
        }
        return;
    }
    if (hi == 0x50 || hi == 0x60) {
        uint64_t cnt = 0;
        if (bp_read_count(bp, p, m & 0x0F, &cnt, &p) != 0) { bp_append(out, cap, pos, "str?"); return; }
        if (bp_key_allowlisted(key_ctx)) {
            char sv[48];
            if (bp_get_str(bp, idx, sv, sizeof sv) == 0) {
                snprintf(tmp, sizeof tmp, "'%s'", sv);
                bp_append(out, cap, pos, tmp);
                return;
            }
        }
        snprintf(tmp, sizeof tmp, "str(%" PRIu64 ")", cnt);
        bp_append(out, cap, pos, tmp);
        return;
    }
    if (hi == 0xA0) {
        size_t epos = 0; uint64_t cnt = 0;
        if (bp_array_info(bp, idx, &epos, &cnt) != 0) { bp_append(out, cap, pos, "[?]"); return; }
        bp_append(out, cap, pos, "[");
        uint64_t lim = (cnt > 12) ? 12 : cnt;
        for (uint64_t i = 0; i < lim; i++) {
            if (i > 0) bp_append(out, cap, pos, ",");
            uint64_t ei = bp_rd_be(bp->buf + epos + (size_t)i * bp->ref_sz, bp->ref_sz);
            bp_dump_rec(bp, ei, key_ctx, depth + 1, out, cap, pos);
        }
        if (cnt > lim) bp_append(out, cap, pos, ",...");
        bp_append(out, cap, pos, "]");
        return;
    }
    if (hi == 0xD0) {
        uint64_t cnt = 0;
        if (bp_read_count(bp, p, m & 0x0F, &cnt, &p) != 0 || cnt > 256 ||
            cnt * 2 * bp->ref_sz > bp->off_tbl - p) {
            bp_append(out, cap, pos, "{?}");
            return;
        }
        size_t vpos = p + (size_t)cnt * bp->ref_sz;
        bp_append(out, cap, pos, "{");
        uint64_t lim = (cnt > 32) ? 32 : cnt;
        for (uint64_t i = 0; i < lim; i++) {
            if (i > 0) bp_append(out, cap, pos, ",");
            uint64_t ki = bp_rd_be(bp->buf + p + (size_t)i * bp->ref_sz, bp->ref_sz);
            uint64_t vi = bp_rd_be(bp->buf + vpos + (size_t)i * bp->ref_sz, bp->ref_sz);
            char ks[48] = "?";
            (void)bp_get_str(bp, ki, ks, sizeof ks);
            bp_append(out, cap, pos, ks);
            bp_append(out, cap, pos, ":");
            bp_dump_rec(bp, vi, ks, depth + 1, out, cap, pos);
        }
        if (cnt > lim) bp_append(out, cap, pos, ",...");
        bp_append(out, cap, pos, "}");
        return;
    }
    snprintf(tmp, sizeof tmp, "t0x%02x", m);
    bp_append(out, cap, pos, tmp);
}

static void dump_plist(const char *tag, const uint8_t *body, size_t blen)
{
    if (!body || blen < 40) return;
    bp_t bp;
    if (bp_init(&bp, body, blen) != 0) return;
    char out[900];
    out[0] = 0;
    size_t pos = 0;
    bp_dump_rec(&bp, bp.top_obj, NULL, 0, out, sizeof out, &pos);
    wc_log("AirPlay plist[%s] (%uB): %s", tag, (unsigned)blen, out);
}

/* ---------- Real Apple Binary Plist (bplist00) Writer (fixed 2B refs, 4B offsets) ---------- */
#define BPW_MAX_OBJS 768
typedef struct {
    wc_buf_t body;
    uint32_t offs[BPW_MAX_OBJS];
    int nobjs;
    int err;
} bpw_t;

static void bpw_init(bpw_t *w)
{
    memset(w, 0, sizeof *w);
    if (wc_buf_put(&w->body, "bplist00", 8) != 0) w->err = 1;
}

static void bpw_free(bpw_t *w) { wc_buf_free(&w->body); }

static int bpw_begin_obj(bpw_t *w)
{
    if (w->err || w->nobjs >= BPW_MAX_OBJS) { w->err = 1; return -1; }
    int id = w->nobjs++;
    w->offs[id] = (uint32_t)w->body.n;
    return id;
}

static void bpw_put_u8(bpw_t *w, uint8_t b)
{
    if (!w->err && wc_buf_put(&w->body, &b, 1) != 0) w->err = 1;
}

static void bpw_put_hdr(bpw_t *w, uint8_t tag_hi, size_t cnt)
{
    if (cnt < 15) {
        bpw_put_u8(w, (uint8_t)(tag_hi | cnt));
    } else if (cnt <= 0xFF) {
        bpw_put_u8(w, (uint8_t)(tag_hi | 0x0F));
        bpw_put_u8(w, 0x10);
        bpw_put_u8(w, (uint8_t)cnt);
    } else {
        uint8_t b[2]; wr_be16(b, (uint16_t)cnt);
        bpw_put_u8(w, (uint8_t)(tag_hi | 0x0F));
        bpw_put_u8(w, 0x11);
        if (!w->err && wc_buf_put(&w->body, b, 2) != 0) w->err = 1;
    }
}

static int bpw_bool(bpw_t *w, int v)
{
    int id = bpw_begin_obj(w);
    bpw_put_u8(w, v ? 0x09 : 0x08);
    return id;
}

static int bpw_uint(bpw_t *w, uint64_t v)
{
    int id = bpw_begin_obj(w);
    if (v <= 0xFF) {
        bpw_put_u8(w, 0x10); bpw_put_u8(w, (uint8_t)v);
    } else if (v <= 0xFFFF) {
        uint8_t b[2]; wr_be16(b, (uint16_t)v);
        bpw_put_u8(w, 0x11);
        if (!w->err && wc_buf_put(&w->body, b, 2) != 0) w->err = 1;
    } else if (v <= 0xFFFFFFFFULL) {
        uint8_t b[4]; wr_be32(b, (uint32_t)v);
        bpw_put_u8(w, 0x12);
        if (!w->err && wc_buf_put(&w->body, b, 4) != 0) w->err = 1;
    } else {
        uint8_t b[8];
        wr_be32(b, (uint32_t)(v >> 32));
        wr_be32(b + 4, (uint32_t)(v & 0xFFFFFFFFULL));
        bpw_put_u8(w, 0x13);
        if (!w->err && wc_buf_put(&w->body, b, 8) != 0) w->err = 1;
    }
    return id;
}

/* CoreFoundation CFBinaryPlist requires negative integers to be 8-byte (0x13) two's complement */
static int bpw_sint(bpw_t *w, int64_t v)
{
    if (v >= 0) return bpw_uint(w, (uint64_t)v);
    int id = bpw_begin_obj(w);
    uint64_t u = (uint64_t)v;
    uint8_t b[8];
    wr_be32(b, (uint32_t)(u >> 32));
    wr_be32(b + 4, (uint32_t)(u & 0xFFFFFFFFULL));
    bpw_put_u8(w, 0x13);
    if (!w->err && wc_buf_put(&w->body, b, 8) != 0) w->err = 1;
    return id;
}

static int bpw_str(bpw_t *w, const char *s)
{
    int id = bpw_begin_obj(w);
    size_t l = strlen(s);
    bpw_put_hdr(w, 0x50, l);
    if (!w->err && l > 0 && wc_buf_put(&w->body, s, l) != 0) w->err = 1;
    return id;
}

static int bpw_data(bpw_t *w, const uint8_t *d, size_t l)
{
    int id = bpw_begin_obj(w);
    bpw_put_hdr(w, 0x40, l);
    if (!w->err && l > 0 && wc_buf_put(&w->body, d, l) != 0) w->err = 1;
    return id;
}

static int bpw_array(bpw_t *w, const int *elems, int cnt)
{
    int id = bpw_begin_obj(w);
    bpw_put_hdr(w, 0xA0, (size_t)cnt);
    for (int i = 0; i < cnt; i++) {
        uint8_t r[2]; wr_be16(r, (uint16_t)elems[i]);
        if (!w->err && wc_buf_put(&w->body, r, 2) != 0) w->err = 1;
    }
    return id;
}

static int bpw_dict(bpw_t *w, const int *keys, const int *vals, int cnt)
{
    int id = bpw_begin_obj(w);
    bpw_put_hdr(w, 0xD0, (size_t)cnt);
    for (int i = 0; i < cnt; i++) {
        uint8_t r[2]; wr_be16(r, (uint16_t)keys[i]);
        if (!w->err && wc_buf_put(&w->body, r, 2) != 0) w->err = 1;
    }
    for (int i = 0; i < cnt; i++) {
        uint8_t r[2]; wr_be16(r, (uint16_t)vals[i]);
        if (!w->err && wc_buf_put(&w->body, r, 2) != 0) w->err = 1;
    }
    return id;
}

static int bpw_finish(bpw_t *w, int top_obj)
{
    if (w->err || top_obj < 0 || top_obj >= w->nobjs) return -1;
    uint32_t off_tbl = (uint32_t)w->body.n;
    for (int i = 0; i < w->nobjs; i++) {
        uint8_t o[4]; wr_be32(o, w->offs[i]);
        if (wc_buf_put(&w->body, o, 4) != 0) { w->err = 1; return -1; }
    }
    uint8_t tr[32];
    memset(tr, 0, sizeof tr);
    tr[6] = 4; /* offset_int_size = 4 */
    tr[7] = 2; /* object_ref_size = 2 */
    wr_be32(tr + 12, (uint32_t)w->nobjs);
    wr_be32(tr + 20, (uint32_t)top_obj);
    wr_be32(tr + 28, off_tbl);
    if (wc_buf_put(&w->body, tr, 32) != 0) { w->err = 1; return -1; }
    return 0;
}

/* ---------- Core AirPlay Init / Free / Socket Resets ---------- */
void wc_airplay_init(wc_airplay_t *ap, int w, int h, int fps, int dpi, wc_mfi_t *mfi,
                     wc_ap_tx_fn tx_fn, void *tx_ctx,
                     wc_ap_video_fn video_fn, void *video_ctx,
                     wc_ap_audio_fn audio_fn, void *audio_ctx)
{
    memset(ap, 0, sizeof *ap);
    ap->width  = (w > 0) ? w : 1280;
    ap->height = (h > 0) ? h : 720;
    ap->fps    = (fps > 0) ? fps : 20;
    ap->dpi    = (dpi > 0) ? dpi : 180;
    ap->video_port = 7010;
    ap->audio_port = 7012;
    ap->audio_ctrl_port = 7014;
    ap->event_port = 7001;
    ap->timing_port = 7013;
    ap->ctrl_cseq = 100;
    ap->session_et = 0; /* Unset: NEVER silently default to unencrypted media! */
    ap->mfi = mfi;
    ap->tx_fn = tx_fn; ap->tx_ctx = tx_ctx;
    ap->video_fn = video_fn; ap->video_ctx = video_ctx;
    ap->audio_fn = audio_fn; ap->audio_ctx = audio_ctx;
    mbedtls_aes_init(&ap->sap_aes);
    mbedtls_aes_init(&ap->vid_aes);
    mbedtls_entropy_init(&ap->ent);
    mbedtls_ctr_drbg_init(&ap->drbg);
    const char *pers = "dhwc-airplay-rng";
    if (mbedtls_ctr_drbg_seed(&ap->drbg, mbedtls_entropy_func, &ap->ent,
                              (const unsigned char *)pers, strlen(pers)) == 0) {
        ap->rng_inited = 1;
    }
    wc_hap_init(&ap->hap, NULL, ap->rng_inited ? &ap->drbg : NULL);
}

int wc_airplay_set_store_dir(wc_airplay_t *ap, const char *store_dir)
{
    if (!ap) return -1;
    /* Bind persistent HAP identity/peers WITHOUT discarding precomputed 3072-bit SRP v/B! */
    return wc_hap_bind_store(&ap->hap, store_dir);
}

void wc_airplay_free(wc_airplay_t *ap)
{
    if (!ap) return;
    wc_hap_free(&ap->hap);
    wc_buf_free(&ap->rx_buf);
    wc_buf_free(&ap->event_rx_buf);
    wc_buf_free(&ap->vid_rx_buf);
    wc_buf_free(&ap->sps_pps);
    mbedtls_aes_free(&ap->sap_aes);
    mbedtls_aes_free(&ap->vid_aes);
    if (ap->rng_inited) {
        mbedtls_ctr_drbg_free(&ap->drbg);
        mbedtls_entropy_free(&ap->ent);
        ap->rng_inited = 0;
    }
}

static void ap_session_reset(wc_airplay_t *ap)
{
    if (ap->mic_active && ap->mic_ctl_fn) ap->mic_ctl_fn(ap->mic_ctl_ctx, 0, 0);
    ap->mic_active = 0;
    ap->mic_cipher = WC_CIPHER_NONE;
    ap->mic_peer_port = 0;
    ap->streaming = 0;
    ap->ctrl_recording = 0;
    ap->video_configured = 0;
    ap->record_ms = 0;
    ap->req_ui_sent = 0;
    ap->screen_owner_entity = 0;
    ap->encrypted = 0;
    ap->session_et = 0;
    ap->has_base_aes = 0;
    ap->mfi_sap_ready = 0;
    ap->vid_cipher = WC_CIPHER_NONE;
    ap->has_vid_alt_key = 0;
    ap->vid_key_locked = 0;
    ap->vid_chacha_cnt = 0;
    ap->vid_rx_buf.n = 0;
    ap->aud_cipher = WC_CIPHER_NONE;
    ap->aud_ct = 0;
    ap->aud_sr = 0;
    ap->aud_ch = 0;
    ap->aud_type = 0;
    ap->bt_sup_cnt = 0;
    ap->mic_conn_id = 0;
    ap->mic_pend_n = 0;
    ap->ntp_offset = 0;
    ap->ntp_synced = 0;
    ap->timing_t1 = 0;
    ap->alt_audio_until_ms = 0;
    ap->peer_timing_port = 0;
    memset(ap->aud_slots, 0, sizeof ap->aud_slots);
    ap->hap.verified = 0;
    memset(ap->hap.session_secret, 0, sizeof ap->hap.session_secret);
    ap->hap.session_secret_len = 0;
    ap->hap.event_ch.active = 0;
    ap->hap.event_ch.frame_rx.n = 0;
}

void wc_airplay_on_rtsp_open(wc_airplay_t *ap)
{
    if (!ap) return;
    ap->rx_buf.n = 0;
    ap_session_reset(ap);
    wc_hap_reset_ctrl_conn(&ap->hap);
}

void wc_airplay_on_rtsp_close(wc_airplay_t *ap)
{
    if (!ap) return;
    ap->rx_buf.n = 0;
    ap_session_reset(ap);
    wc_hap_reset_ctrl_conn(&ap->hap);
}

void wc_airplay_on_event_open(wc_airplay_t *ap)
{
    if (!ap) return;
    ap->event_open = 1;
    ap->event_rx_buf.n = 0;
    wc_hap_reset_event_conn(&ap->hap);
}

void wc_airplay_on_event_close(wc_airplay_t *ap)
{
    if (!ap) return;
    ap->event_open = 0;
    ap->event_rx_buf.n = 0;
    ap->hap.event_ch.active = 0;
    ap->hap.event_ch.frame_rx.n = 0;
}

static int sap_x25519_exchange(wc_airplay_t *ap, const uint8_t peer_pub_le[32], uint8_t my_pub_le[32])
{
    if (!ap->rng_inited) return -1;
    mbedtls_ecp_group grp;
    mbedtls_mpi d, z;
    mbedtls_ecp_point Q, Qp;
    mbedtls_ecp_group_init(&grp);
    mbedtls_mpi_init(&d); mbedtls_mpi_init(&z);
    mbedtls_ecp_point_init(&Q); mbedtls_ecp_point_init(&Qp);
    int rc = -1;

    uint8_t peer_clean[32];
    memcpy(peer_clean, peer_pub_le, 32);
    peer_clean[31] &= 0x7FU; /* RFC 7748 sec 5 */
    if (mbedtls_ecp_group_load(&grp, MBEDTLS_ECP_DP_CURVE25519) != 0) goto out;
    if (mbedtls_ecdh_gen_public(&grp, &d, &Q, mbedtls_ctr_drbg_random, &ap->drbg) != 0) goto out;
    if (mbedtls_mpi_write_binary_le(&Q.X, my_pub_le, 32) != 0) goto out;
    if (mbedtls_mpi_lset(&Qp.Z, 1) != 0) goto out;
    if (mbedtls_mpi_read_binary_le(&Qp.X, peer_clean, 32) != 0) goto out;
    if (mbedtls_ecdh_compute_shared(&grp, &z, &Qp, &d, mbedtls_ctr_drbg_random, &ap->drbg) != 0) goto out;
    if (mbedtls_mpi_write_binary_le(&z, ap->sap_shared_secret, 32) != 0) goto out;
    rc = 0;
out:
    mbedtls_ecp_point_free(&Q); mbedtls_ecp_point_free(&Qp);
    mbedtls_mpi_free(&d); mbedtls_mpi_free(&z);
    mbedtls_ecp_group_free(&grp);
    return rc;
}

static void setup_video_aes_ctr(wc_airplay_t *ap, uint64_t stream_conn_id)
{
    uint8_t key16[16], iv16[16];
    if (stream_conn_id != 0) {
        char id_str[32];
        int idl = snprintf(id_str, sizeof id_str, "%" PRIu64, stream_conn_id);
        uint8_t h[64];
        mbedtls_sha512_context s;

        /* Exact ASCII lengths: "AirPlayStreamKey" = 16, "AirPlayStreamIV" = 15 (NO trailing NUL!) */
        mbedtls_sha512_init(&s);
        mbedtls_sha512_starts_ret(&s, 0);
        mbedtls_sha512_update_ret(&s, (const uint8_t *)"AirPlayStreamKey", 16);
        mbedtls_sha512_update_ret(&s, (const uint8_t *)id_str, (size_t)idl);
        mbedtls_sha512_update_ret(&s, ap->base_aes_key, 16);
        mbedtls_sha512_finish_ret(&s, h);
        memcpy(key16, h, 16);
        mbedtls_sha512_free(&s);

        mbedtls_sha512_init(&s);
        mbedtls_sha512_starts_ret(&s, 0);
        mbedtls_sha512_update_ret(&s, (const uint8_t *)"AirPlayStreamIV", 15);
        mbedtls_sha512_update_ret(&s, (const uint8_t *)id_str, (size_t)idl);
        mbedtls_sha512_update_ret(&s, ap->base_aes_key, 16);
        mbedtls_sha512_finish_ret(&s, h);
        memcpy(iv16, h, 16);
        mbedtls_sha512_free(&s);
    } else {
        memcpy(key16, ap->base_aes_key, 16);
        memcpy(iv16, ap->base_aes_iv, 16);
    }

    mbedtls_aes_setkey_enc(&ap->vid_aes, key16, 128);
    memcpy(ap->vid_iv, iv16, 16);
    memset(ap->vid_stream_blk, 0, sizeof ap->vid_stream_blk);
    ap->vid_nc_off = 0;
    ap->vid_cipher = WC_CIPHER_AES_CTR;
    ap->vid_bad_nal_logs = 0;
    ap->vid_frame_cnt = 0;
    ap->vid_stat_frames = 0;
    ap->vid_stat_idr = 0;
    ap->vid_stat_max_frame = 0;
    ap->vid_stat_bytes = 0;
    ap->vid_stat_last_ms = 0;
    wc_log("AirPlay video AES-128-CTR armed (streamConnectionID=%" PRIu64 ")", stream_conn_id);
}

/* ---------- HAP-Aware Unified Channel Sender (:7000 Control vs :7001 Event) ---------- */
static int ap_chan_send(wc_airplay_t *ap, int is_event, const uint8_t *raw, size_t raw_len)
{
    if (!ap || !raw || !raw_len) return -1;
    wc_ap_tx_fn fn = is_event ? ap->event_tx_fn : ap->tx_fn;
    void *ctx      = is_event ? ap->event_tx_ctx : ap->tx_ctx;
    wc_hap_chan_t *ch = is_event ? &ap->hap.event_ch : &ap->hap.ctrl_ch;
    if (!fn) return -1;
    if (!ch->active) {
        return fn(ctx, raw, raw_len);
    }
    wc_buf_t enc = { NULL, 0, 0 };
    int rc = -1;
    if (wc_hap_chan_encrypt_pack(ch, raw, raw_len, &enc) == 0 && enc.n > 0) {
        rc = fn(ctx, enc.p, enc.n);
    }
    wc_buf_free(&enc);
    return rc;
}

static int rtsp_send_status_ex(wc_airplay_t *ap, int is_event, int is_http, int code, const char *reason,
                               const char *cseq, const char *ctype, const char *extra_hdr,
                               const uint8_t *body, size_t blen)
{
    char hdr[640];
    int hn = snprintf(hdr, sizeof hdr,
        "%s %d %s\r\n"
        "%s%s%s"
        "%s%s%s"
        "%s"
        "Content-Length: %u\r\n"
        "Server: AirTunes/%s\r\n\r\n",
        is_http ? "HTTP/1.1" : "RTSP/1.0", code, reason,
        (cseq && cseq[0]) ? "CSeq: " : "", (cseq && cseq[0]) ? cseq : "", (cseq && cseq[0]) ? "\r\n" : "",
        (ctype && ctype[0]) ? "Content-Type: " : "", (ctype && ctype[0]) ? ctype : "", (ctype && ctype[0]) ? "\r\n" : "",
        extra_hdr ? extra_hdr : "",
        (unsigned)blen, ap->hap.srcvers);
    if (hn <= 0 || (size_t)hn >= sizeof hdr) return -1;

    wc_buf_t pkt = { NULL, 0, 0 };
    int rc = -1;
    if (wc_buf_put(&pkt, hdr, (size_t)hn) == 0 &&
        (blen == 0 || !body || wc_buf_put(&pkt, body, blen) == 0)) {
        rc = ap_chan_send(ap, is_event, pkt.p, pkt.n);
    }
    wc_buf_free(&pkt);
    return rc;
}

static int rtsp_send_resp(wc_airplay_t *ap, int is_event, int is_http, const char *cseq,
                          const char *ctype, const uint8_t *body, size_t blen)
{
    return rtsp_send_status_ex(ap, is_event, is_http, 200, "OK", cseq, ctype, NULL, body, blen);
}

static void extract_hdr_val_ci(const char *req, const char *key, char *out, size_t sz)
{
    out[0] = 0;
    size_t klen = strlen(key);
    const char *line = req;
    while (line && *line) {
        if (strncasecmp(line, key, klen) == 0) {
            const char *p = line + klen;
            while (*p == ' ' || *p == '\t') p++;
            size_t i = 0;
            while (*p && *p != '\r' && *p != '\n' && i + 1 < sz) out[i++] = *p++;
            out[i] = 0;
            return;
        }
        const char *nl = strchr(line, '\n');
        line = nl ? (nl + 1) : NULL;
    }
}

/* ---------- Build Real Binary Plist (bplist00) GET /info Response ---------- */
static int build_resource_dict_ex(bpw_t *w, uint64_t res_id, uint64_t prio,
                                  uint64_t take_c, uint64_t borrow_c, uint64_t unborrow_c)
{
    int rk[6], rv[6];
    rk[0] = bpw_str(w, "resourceID");         rv[0] = bpw_uint(w, res_id);
    rk[1] = bpw_str(w, "transferType");       rv[1] = bpw_uint(w, 1);   /* Take */
    rk[2] = bpw_str(w, "transferPriority");   rv[2] = bpw_uint(w, prio); /* 100=NiceToHave, 500=UserInitiated */
    rk[3] = bpw_str(w, "takeConstraint");     rv[3] = bpw_uint(w, take_c); /* 100=Anytime, 500=UserInitiated, 1000=Never */
    rk[4] = bpw_str(w, "borrowConstraint");   rv[4] = bpw_uint(w, borrow_c);
    rk[5] = bpw_str(w, "unborrowConstraint"); rv[5] = bpw_uint(w, unborrow_c);
    return bpw_dict(w, rk, rv, 6);
}

static int build_resource_dict(bpw_t *w, uint64_t res_id)
{
    return build_resource_dict_ex(w, res_id, 100, 100, 100, 100);
}

/* Uncompressed 16-bit PCM only (audioFormat bits): 16k mono 0x10, 24k mono 0x40, 44.1k mono 0x400 / stereo 0x800.
 * Every entry names its audioType: without them the iPhone opens no audio stream over the cable. One audioFormat
 * covers both directions of a stream, so the types that open the microphone get the same mask for in and out. */
static int build_audio_format(bpw_t *w, int type, const char *atype, uint64_t out_mask, uint64_t in_mask)
{
    int k[4], v[4], n = 0;
    k[n] = bpw_str(w, "type");               v[n++] = bpw_uint(w, (uint64_t)type);
    k[n] = bpw_str(w, "audioType");          v[n++] = bpw_str(w, atype);
    k[n] = bpw_str(w, "audioOutputFormats"); v[n++] = bpw_uint(w, out_mask);
    if (in_mask) {
        k[n] = bpw_str(w, "audioInputFormats"); v[n++] = bpw_uint(w, in_mask);
    }
    return bpw_dict(w, k, v, n);
}

static int build_audio_latency(bpw_t *w, int type, const char *atype)
{
    int k[4], v[4], n = 0;
    k[n] = bpw_str(w, "type");                v[n++] = bpw_uint(w, (uint64_t)type);
    if (atype) {
        k[n] = bpw_str(w, "audioType");       v[n++] = bpw_str(w, atype);
    }
    k[n] = bpw_str(w, "inputLatencyMicros");  v[n++] = bpw_uint(w, 0);
    k[n] = bpw_str(w, "outputLatencyMicros"); v[n++] = bpw_uint(w, 0);
    return bpw_dict(w, k, v, n);
}

/* Bluetooth audio mode: exactly the audio part of /info that R1.4.14 sent. With it the iPhone showed the picture in the
 * car, opened no AirPlay audio stream and kept music, Siri and calls on the car's Bluetooth. An empty list and no main
 * audio resource were never tried in the car, so they are not used. */
static int bt_audio_dict(bpw_t *w, int type, const char *atype, const char *k_out, uint64_t out, const char *k_in, uint64_t in)
{
    int k[4], v[4], n = 0;
    k[n] = bpw_str(w, "type");          v[n++] = bpw_uint(w, (uint64_t)type);
    if (atype) { k[n] = bpw_str(w, "audioType"); v[n++] = bpw_str(w, atype); }
    k[n] = bpw_str(w, k_out);           v[n++] = bpw_uint(w, out);
    if (k_in) { k[n] = bpw_str(w, k_in); v[n++] = bpw_uint(w, in); }
    return bpw_dict(w, k, v, n);
}

static int build_hid_device(bpw_t *w, const char *name, const char *uuid, const uint8_t *desc, size_t dlen)
{
    int k[7], v[7];
    k[0] = bpw_str(w, "name");           v[0] = bpw_str(w, name);
    k[1] = bpw_str(w, "uuid");           v[1] = bpw_str(w, uuid);
    k[2] = bpw_str(w, "displayUUID");    v[2] = bpw_str(w, UUID_DISPLAY);
    k[3] = bpw_str(w, "hidProductID");   v[3] = bpw_uint(w, 1);
    k[4] = bpw_str(w, "hidVendorID");    v[4] = bpw_uint(w, 2);
    k[5] = bpw_str(w, "hidCountryCode"); v[5] = bpw_uint(w, 0);
    k[6] = bpw_str(w, "hidDescriptor");  v[6] = bpw_data(w, desc, dlen);
    return bpw_dict(w, k, v, 7);
}

static int handle_get_info(wc_airplay_t *ap, int is_event, int is_http, const char *cseq)
{
    int phys_w = (ap->width * 254) / (ap->dpi * 10);
    int phys_h = (ap->height * 254) / (ap->dpi * 10);

    bpw_t w;
    bpw_init(&w);

    /* Display dictionary (8 keys) */
    int dk[8], dv[8];
    dk[0] = bpw_str(&w, "widthPixels");        dv[0] = bpw_uint(&w, (uint64_t)ap->width);
    dk[1] = bpw_str(&w, "heightPixels");       dv[1] = bpw_uint(&w, (uint64_t)ap->height);
    dk[2] = bpw_str(&w, "widthPhysical");      dv[2] = bpw_uint(&w, (uint64_t)phys_w);
    dk[3] = bpw_str(&w, "heightPhysical");     dv[3] = bpw_uint(&w, (uint64_t)phys_h);
    dk[4] = bpw_str(&w, "maxFPS");             dv[4] = bpw_uint(&w, (uint64_t)ap->fps);
    dk[5] = bpw_str(&w, "primaryInputDevice"); dv[5] = bpw_uint(&w, 1);
    dk[6] = bpw_str(&w, "features");           dv[6] = bpw_uint(&w, 0x0A); /* high-fidelity touch + knob */
    dk[7] = bpw_str(&w, "uuid");               dv[7] = bpw_str(&w, UUID_DISPLAY);
    int disp_dict = bpw_dict(&w, dk, dv, 8);
    int displays_arr = bpw_array(&w, &disp_dict, 1);

    int af_arr[8], af_cnt = 0;
    int al_arr[8], al_cnt = 0;
    if (ap->bt_audio_only == 0) {
        af_arr[af_cnt++] = build_audio_format(&w, 100, "compatibility",     0x050, 0x050);
        af_arr[af_cnt++] = build_audio_format(&w, 100, "default",           0x050, 0x050);
        af_arr[af_cnt++] = build_audio_format(&w, 100, "telephony",         0x050, 0x050);
        af_arr[af_cnt++] = build_audio_format(&w, 100, "speechRecognition", 0x050, 0x050);
        af_arr[af_cnt++] = build_audio_format(&w, 100, "media",             0x800, 0);
        af_arr[af_cnt++] = build_audio_format(&w, 100, "alert",             0xC00, 0);
        af_arr[af_cnt++] = build_audio_format(&w, 101, "default",           0xC00, 0);
        af_arr[af_cnt++] = build_audio_format(&w, 101, "compatibility",     0xC00, 0);

        al_arr[al_cnt++] = build_audio_latency(&w, 100, NULL);
        al_arr[al_cnt++] = build_audio_latency(&w, 100, "default");
        al_arr[al_cnt++] = build_audio_latency(&w, 100, "media");
        al_arr[al_cnt++] = build_audio_latency(&w, 100, "telephony");
        al_arr[al_cnt++] = build_audio_latency(&w, 100, "speechRecognition");
        al_arr[al_cnt++] = build_audio_latency(&w, 100, "alert");
        al_arr[al_cnt++] = build_audio_latency(&w, 101, NULL);
        al_arr[al_cnt++] = build_audio_latency(&w, 101, "default");
    } else if (ap->bt_audio_only == 1) {
        /* Split mode: keep Main Audio (music/calls/Siri) on car Bluetooth via R1.4.14 type=100 + Never constraints,
         * while advertising spec-compliant AltAudio (type=101) so CarPlay navigation prompts mix via stock navi! */
        static const char OF[] = "audioOutputFormats", IF[] = "audioInputFormats";
        static const char OL[] = "outputLatencyMicros", IL[] = "inputLatencyMicros";
        af_arr[af_cnt++] = bt_audio_dict(&w, 100, NULL,                OF, 0x810, NULL, 0);
        af_arr[af_cnt++] = bt_audio_dict(&w, 100, "media",             OF, 0x800, NULL, 0);
        af_arr[af_cnt++] = bt_audio_dict(&w, 100, "speechRecognition", OF, 0x810, IF, 0x10);
        af_arr[af_cnt++] = bt_audio_dict(&w, 100, "telephony",         OF, 0x810, IF, 0x10);
        af_arr[af_cnt++] = build_audio_format(&w, 101, "compatibility", 0xC00, 0);
        af_arr[af_cnt++] = build_audio_format(&w, 101, "default",       0xC00, 0);
        af_arr[af_cnt++] = build_audio_format(&w, 101, "alert",         0xC00, 0);

        al_arr[al_cnt++] = bt_audio_dict(&w, 100, "media",             OL, 50000, NULL, 0);
        al_arr[al_cnt++] = bt_audio_dict(&w, 100, "speechRecognition", OL, 50000, IL, 50000);
        al_arr[al_cnt++] = bt_audio_dict(&w, 100, "telephony",         OL, 50000, IL, 50000);
        al_arr[al_cnt++] = build_audio_latency(&w, 101, NULL);
        al_arr[al_cnt++] = build_audio_latency(&w, 101, "default");
        al_arr[al_cnt++] = build_audio_latency(&w, 101, "alert");
    } else {
        /* All-BT fallback (WC_BT_AUDIO=2): exact R1.4.14 audio section (zero USB audio streams) */
        static const char OF[] = "audioOutputFormats", IF[] = "audioInputFormats";
        static const char OL[] = "outputLatencyMicros", IL[] = "inputLatencyMicros";
        af_arr[af_cnt++] = bt_audio_dict(&w, 100, NULL,                OF, 0x810, NULL, 0);
        af_arr[af_cnt++] = bt_audio_dict(&w, 100, "media",             OF, 0x800, NULL, 0);
        af_arr[af_cnt++] = bt_audio_dict(&w, 100, "speechRecognition", OF, 0x810, IF, 0x10);
        af_arr[af_cnt++] = bt_audio_dict(&w, 100, "telephony",         OF, 0x810, IF, 0x10);
        af_arr[af_cnt++] = bt_audio_dict(&w, 101, NULL,                OF, 0x800, NULL, 0);
        af_arr[af_cnt++] = bt_audio_dict(&w, 101, "alert",             OF, 0x800, NULL, 0);

        al_arr[al_cnt++] = bt_audio_dict(&w, 100, "media",             OL, 50000, NULL, 0);
        al_arr[al_cnt++] = bt_audio_dict(&w, 100, "speechRecognition", OL, 50000, IL, 50000);
        al_arr[al_cnt++] = bt_audio_dict(&w, 100, "telephony",         OL, 50000, IL, 50000);
        al_arr[al_cnt++] = bt_audio_dict(&w, 101, "alert",             OL, 50000, NULL, 0);
    }
    int audio_formats = bpw_array(&w, af_arr, af_cnt);
    int audio_latencies = bpw_array(&w, al_arr, al_cnt);

    uint8_t touch_desc[HID_TOUCH_DESC_LEN];
    size_t touch_dlen = build_touch_desc(touch_desc, ap->width, ap->height);
    int hids[4];
    hids[0] = build_hid_device(&w, "Touch Screen", UUID_TOUCH, touch_desc, touch_dlen);
    hids[1] = build_hid_device(&w, "Knob",         UUID_KNOB,  HID_KNOB_DESC,  sizeof HID_KNOB_DESC);
    hids[2] = build_hid_device(&w, "Media Keys",   UUID_MEDIA, HID_MEDIA_DESC, sizeof HID_MEDIA_DESC);
    hids[3] = build_hid_device(&w, "Telephony",    UUID_PHONE, HID_PHONE_DESC, sizeof HID_PHONE_DESC);
    int hid_devices = bpw_array(&w, hids, 4);

    /* AIS CarPlay initialModes / modes: resources[] + appStates[] */
    int res_elems[2];
    int res_cnt = 0;
    res_elems[res_cnt++] = build_resource_dict(&w, 1); /* Main Screen */
    if (ap->bt_audio_only == 1) {
        /* Car keeps Main Audio (Bluetooth/FM) with Never(1000) constraints so iOS routes nav guidance to AltAudio(101) */
        res_elems[res_cnt++] = build_resource_dict_ex(&w, 2, 500, 1000, 1000, 1000);
    } else {
        res_elems[res_cnt++] = build_resource_dict(&w, 2); /* Main Audio */
    }
    int res_arr = bpw_array(&w, res_elems, res_cnt);

    int as0_k[2], as0_v[2];
    as0_k[0] = bpw_str(&w, "appStateID"); as0_v[0] = bpw_uint(&w, 1);  /* Speech */
    as0_k[1] = bpw_str(&w, "speechMode"); as0_v[1] = bpw_sint(&w, -1); /* None (-1) */
    int as0 = bpw_dict(&w, as0_k, as0_v, 2);

    int as1_k[2], as1_v[2];
    as1_k[0] = bpw_str(&w, "appStateID"); as1_v[0] = bpw_uint(&w, 2);  /* PhoneCall */
    as1_k[1] = bpw_str(&w, "state");      as1_v[1] = bpw_bool(&w, 0);
    int as1 = bpw_dict(&w, as1_k, as1_v, 2);

    int as2_k[2], as2_v[2];
    as2_k[0] = bpw_str(&w, "appStateID"); as2_v[0] = bpw_uint(&w, 3);  /* TurnByTurn */
    as2_k[1] = bpw_str(&w, "state");      as2_v[1] = bpw_bool(&w, 0);
    int as2 = bpw_dict(&w, as2_k, as2_v, 2);

    int as_elems[3] = { as0, as1, as2 };
    int as_arr = bpw_array(&w, as_elems, 3);

    int mk[2], mv[2];
    mk[0] = bpw_str(&w, "resources"); mv[0] = res_arr;
    mk[1] = bpw_str(&w, "appStates"); mv[1] = as_arr;
    int modes_dict = bpw_dict(&w, mk, mv, 2);

    /* Top-level /info dictionary (includes real Ed25519 pk, pi, vv, initialModes & modes) */
    int ext[2];
    ext[0] = bpw_str(&w, "vocoderInfo");
    ext[1] = bpw_str(&w, "enhancedRequestCarUI");
    int ext_arr = bpw_array(&w, ext, 2);
    int tk[32], tv[32];
    int tc = 0;
    tk[tc] = bpw_str(&w, "deviceID");        tv[tc++] = bpw_str(&w, ap->hap.acc_dev);
    tk[tc] = bpw_str(&w, "features");        tv[tc++] = bpw_uint(&w, ap->hap.features);
    tk[tc] = bpw_str(&w, "statusFlags");     tv[tc++] = bpw_uint(&w, 0x04);
    tk[tc] = bpw_str(&w, "vv");              tv[tc++] = bpw_uint(&w, 2);
    tk[tc] = bpw_str(&w, "pk");              tv[tc++] = bpw_data(&w, ap->hap.acc_ltpk, 32);
    tk[tc] = bpw_str(&w, "pi");              tv[tc++] = bpw_str(&w, ap->hap.acc_pi);
    tk[tc] = bpw_str(&w, "protocolVersion"); tv[tc++] = bpw_str(&w, "1.1");
    tk[tc] = bpw_str(&w, "sourceVersion");   tv[tc++] = bpw_str(&w, ap->hap.srcvers);
    tk[tc] = bpw_str(&w, "name");            tv[tc++] = bpw_str(&w, "Genesis DH");
    tk[tc] = bpw_str(&w, "model");           tv[tc++] = bpw_str(&w, "DH92,1");
    tk[tc] = bpw_str(&w, "manufacturer");    tv[tc++] = bpw_str(&w, "Hyundai");
    tk[tc] = bpw_str(&w, "displays");        tv[tc++] = displays_arr;
    tk[tc] = bpw_str(&w, "audioFormats");    tv[tc++] = audio_formats;
    tk[tc] = bpw_str(&w, "audioLatencies");  tv[tc++] = audio_latencies;
    tk[tc] = bpw_str(&w, "hidDevices");      tv[tc++] = hid_devices;
    tk[tc] = bpw_str(&w, "rightHandDrive");  tv[tc++] = bpw_bool(&w, 0);
    tk[tc] = bpw_str(&w, "nightMode");       tv[tc++] = bpw_bool(&w, ap->night_mode);
    tk[tc] = bpw_str(&w, "limitedUI");       tv[tc++] = bpw_bool(&w, 0);
    tk[tc] = bpw_str(&w, "extendedFeatures"); tv[tc++] = ext_arr;
    tk[tc] = bpw_str(&w, "keepAliveLowPower"); tv[tc++] = bpw_bool(&w, 0);
    tk[tc] = bpw_str(&w, "keepAliveSendStatsAsBody"); tv[tc++] = bpw_bool(&w, 0);
    tk[tc] = bpw_str(&w, "initialModes");    tv[tc++] = modes_dict;
    tk[tc] = bpw_str(&w, "modes");           tv[tc++] = modes_dict;
    int top = bpw_dict(&w, tk, tv, tc);

    int rc = -1;
    if (bpw_finish(&w, top) == 0) {
        wc_log("AirPlay RTSP GET /info -> bplist00 (%uB, %dx%d@%dfps, features=0x%" PRIx64 ", hap=%d, bt_only=%d)",
               (unsigned)w.body.n, ap->width, ap->height, ap->fps,
               ap->hap.features, ap->hap.verified, ap->bt_audio_only);
        rc = rtsp_send_resp(ap, is_event, is_http, cseq, "application/x-apple-binary-plist", w.body.p, w.body.n);
    }
    bpw_free(&w);
    return rc;
}

static int bp_truthy(const bp_t *bp, uint64_t idx)
{
    size_t off = 0;
    uint64_t v = 0;
    if (bp_obj_off(bp, idx, &off) == 0 && off < bp->len) {
        if (bp->buf[off] == 0x09) return 1;
        if (bp->buf[off] == 0x08) return 0;
    }
    return (bp_get_uint(bp, idx, &v) == 0 && v != 0);
}

/* Samples per channel in one microphone packet: the phone's framesPerPacket, else the longest of 20/10/5 ms whose
 * encrypted packet still fits a 1452-byte UDP payload. */
static int lpcm_mic_frame(int sr, int ch, uint64_t fpp)
{
    if (ch < 1) ch = 1;
    if (fpp > 0 && fpp * (uint64_t)ch * 2U + 36U <= 1452U) return (int)fpp;
    static const int ms[3] = { 20, 10, 5 };
    for (int i = 0; i < 3; i++) {
        int n = sr * ms[i] / 1000;
        if (n * ch * 2 + 36 <= 1452) return n;
    }
    return sr * 5 / 1000;
}

static wc_aud_slot_t *alloc_aud_slot(wc_airplay_t *ap, uint64_t stype, uint64_t sconn_id)
{
    for (int i = 0; i < 4; i++) {
        if (ap->aud_slots[i].active &&
            (ap->aud_slots[i].conn_id == sconn_id || (sconn_id == 0 && ap->aud_slots[i].type == stype))) {
            return &ap->aud_slots[i];
        }
    }
    for (int i = 0; i < 4; i++) {
        if (!ap->aud_slots[i].active) return &ap->aud_slots[i];
    }
    return &ap->aud_slots[3];
}

/* One-bit LPCM audioFormat values: 0x4 = 8k mono, 0x8 = 8k stereo, then 16k, 24k, 32k, 44.1k, (0x1000/0x2000
 * = 44.1k 24-bit), 48k at 0x4000/0x8000. Returns 1 for a 16-bit LPCM format we can play. */
static int lpcm_from_bits(uint64_t bits, int *sr, int *ch)
{
    static const struct { uint32_t bit; int sr, ch; } t[] = {
        { 0x0004, 8000, 1 },  { 0x0008, 8000, 2 },  { 0x0010, 16000, 1 }, { 0x0020, 16000, 2 },
        { 0x0040, 24000, 1 }, { 0x0080, 24000, 2 }, { 0x0100, 32000, 1 }, { 0x0200, 32000, 2 },
        { 0x0400, 44100, 1 }, { 0x0800, 44100, 2 }, { 0x4000, 48000, 1 }, { 0x8000, 48000, 2 }
    };
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        if (bits & t[i].bit) { *sr = t[i].sr; *ch = t[i].ch; return 1; }
    }
    return 0;
}

/* ---------- Real RTSP SETUP (Phase-1 & Phase-2, HAP DataStream + shk + Legacy MFi-SAP) ---------- */
static int handle_setup_req(wc_airplay_t *ap, int is_event, int is_http, const char *cseq,
                            const uint8_t *body, size_t blen)
{
    bp_t bp;
    int is_bp = (body && blen >= 40 && bp_init(&bp, body, blen) == 0);
    if (body && blen >= 8 && memcmp(body, "bplist00", 8) == 0 && !is_bp) {
        wc_log("AirPlay SETUP rejected: malformed bplist00 (blen=%u)", (unsigned)blen);
        return -1;
    }
    if (is_bp) dump_plist("SETUP", body, blen);

    const uint8_t *ekey = NULL, *eiv = NULL;
    size_t ekey_len = 0, eiv_len = 0;

    if (is_bp) {
        uint64_t v = 0, req_et = 0;
        if (bp_dict_find(&bp, bp.top_obj, "et", &v) == 0 && bp_get_uint(&bp, v, &req_et) == 0) {
            ap->session_et = req_et;
        }
        if (bp_dict_find(&bp, bp.top_obj, "timingPort", &v) == 0) {
            uint64_t tp = 0;
            if (bp_get_uint(&bp, v, &tp) == 0 && tp > 0 && tp <= 65535) {
                ap->peer_timing_port = (uint16_t)tp;
            }
        }
        if (bp_dict_find(&bp, bp.top_obj, "ekey", &v) == 0) bp_get_data(&bp, v, &ekey, &ekey_len);
        if (bp_dict_find(&bp, bp.top_obj, "eiv", &v) == 0)  bp_get_data(&bp, v, &eiv, &eiv_len);
    }

    if (ekey) {
        if (ekey_len == 16 && ap->session_et == 16 && ap->mfi_sap_ready) {
            mbedtls_aes_crypt_ctr(&ap->sap_aes, 16, &ap->sap_nc_off,
                                  ap->sap_iv, ap->sap_stream_blk, ekey, ap->base_aes_key);
            if (eiv && eiv_len == 16) memcpy(ap->base_aes_iv, eiv, 16);
            else memset(ap->base_aes_iv, 0, 16);
            ap->has_base_aes = 1;
            wc_log("AirPlay SETUP Phase-1 MFi-SAP AES key loaded (et=%" PRIu64 " timing=%u)",
                   ap->session_et, ap->peer_timing_port);
        } else if (ekey_len == 16 && (ap->session_et == 1 || !ap->hap.verified)) {
            memcpy(ap->base_aes_key, ekey, 16);
            if (eiv && eiv_len == 16) memcpy(ap->base_aes_iv, eiv, 16);
            else memset(ap->base_aes_iv, 0, 16);
            ap->has_base_aes = 1;
            wc_log("AirPlay SETUP Phase-1 raw 16B ekey loaded (et=%" PRIu64 " timing=%u)",
                   ap->session_et, ap->peer_timing_port);
        } else {
            wc_log("AirPlay SETUP Phase-1 ignoring non-SAP ekey (len=%u et=%" PRIu64 " hap=%d)",
                   (unsigned)ekey_len, ap->session_et, ap->hap.verified);
        }
    }

    bpw_t w;
    bpw_init(&w);
    int rc = -1;

    uint64_t s_arr = 0;
    size_t epos = 0;
    uint64_t scnt = 0;
    if (is_bp && bp_dict_find(&bp, bp.top_obj, "streams", &s_arr) == 0 &&
        bp_array_info(&bp, s_arr, &epos, &scnt) == 0 && scnt > 0) {
        int resp_streams[16];
        int resp_scnt = 0;
        for (uint64_t i = 0; i < scnt && resp_scnt < 16; i++) {
            uint64_t sd = bp_rd_be(bp.buf + epos + (size_t)i * bp.ref_sz, bp.ref_sz);
            uint64_t stype = 0, sconn_id = 0, sct = 1, ssr = 44100, safmt = 0, s_dport = 0, s_input = 0, s_fpp = 0, v = 0;
            int has_conn_id = 0, has_sr = 0;
            const uint8_t *shk = NULL; size_t shk_len = 0;
            char atype[48] = "";
            if (bp_dict_find(&bp, sd, "type", &v) == 0) bp_get_uint(&bp, v, &stype);
            if (bp_dict_find(&bp, sd, "streamConnectionID", &v) == 0 && bp_get_uint(&bp, v, &sconn_id) == 0)
                has_conn_id = 1;
            if (bp_dict_find(&bp, sd, "ct", &v) == 0) bp_get_uint(&bp, v, &sct);
            if (bp_dict_find(&bp, sd, "sr", &v) == 0 && bp_get_uint(&bp, v, &ssr) == 0 && ssr > 0)
                has_sr = 1;
            if (bp_dict_find(&bp, sd, "audioFormat", &v) == 0) bp_get_uint(&bp, v, &safmt);
            int sch = 0;
            {
                int fsr = 0, fch = 0;
                if (lpcm_from_bits(safmt, &fsr, &fch)) { ssr = (uint64_t)fsr; sch = fch; sct = 1; has_sr = 1; }
            }
            if (!has_sr) ssr = 44100;
            if (sch == 0) sch = (ssr <= 24000) ? 1 : 2;
            if (bp_dict_find(&bp, sd, "framesPerPacket", &v) == 0) bp_get_uint(&bp, v, &s_fpp);
            if (bp_dict_find(&bp, sd, "input", &v) == 0) s_input = (uint64_t)bp_truthy(&bp, v);
            if (bp_dict_find(&bp, sd, "dataPort", &v) == 0) bp_get_uint(&bp, v, &s_dport);
            if (bp_dict_find(&bp, sd, "shk", &v) == 0) bp_get_data(&bp, v, &shk, &shk_len);
            if (bp_dict_find(&bp, sd, "audioType", &v) == 0) bp_get_str(&bp, v, atype, sizeof atype);

            uint8_t ds_dl[32], ds_ul[32];
            int has_ds = (ap->hap.verified &&
                          wc_hap_derive_datastream_keys(&ap->hap, sconn_id, ds_dl, ds_ul) == 0);

            wc_log("AirPlay SETUP stream[%" PRIu64 "]: type=%" PRIu64 " connID=%" PRIu64 " ct=%" PRIu64 " sr=%" PRIu64 " afmt=0x%" PRIx64 " audioType='%s' ch=%d input=%" PRIu64 " fpp=%" PRIu64 " peerPort=%" PRIu64 " shk=%u et=%" PRIu64 " hap_ds=%d",
                   i, stype, sconn_id, sct, ssr, safmt, atype, sch, s_input, s_fpp, s_dport, (unsigned)shk_len, ap->session_et, has_ds);

            if (stype == 110) { /* Screen Video */
                ap->has_vid_alt_key = 0;
                ap->vid_key_locked = 0;
                ap->vid_chacha_cnt = 0;
                ap->vid_bad_nal_logs = 0;
                ap->vid_frame_cnt = 0;
                ap->vid_stat_frames = 0;
                ap->vid_stat_idr = 0;
                ap->vid_stat_max_frame = 0;
                ap->vid_stat_bytes = 0;
                ap->vid_stat_last_ms = 0;
                if (ap->session_et == 1 && !ap->hap.verified && !shk) {
                    ap->vid_cipher = WC_CIPHER_NONE;
                    wc_log("AirPlay video explicitly UNENCRYPTED (et=1)");
                } else if (has_ds && shk && shk_len >= 32) {
                    /* Arm DataStream-Output primary + shk fallback; first Poly1305 tag auto-locks exact key! */
                    memcpy(ap->vid_chacha_key, ds_dl, 32);
                    memcpy(ap->vid_alt_chacha_key, shk, 32);
                    ap->has_vid_alt_key = 1;
                    ap->vid_cipher = WC_CIPHER_CHACHA20;
                    wc_log("AirPlay video ChaCha20-Poly1305 armed (DataStream-Output + shk dual-candidate)");
                } else if (shk && shk_len >= 32) {
                    memcpy(ap->vid_chacha_key, shk, 32);
                    ap->vid_key_locked = 1;
                    ap->vid_cipher = WC_CIPHER_CHACHA20;
                    wc_log("AirPlay video ChaCha20-Poly1305 armed (shk)");
                } else if (has_ds) {
                    memcpy(ap->vid_chacha_key, ds_dl, 32);
                    ap->vid_key_locked = 1;
                    ap->vid_cipher = WC_CIPHER_CHACHA20;
                    wc_log("AirPlay video ChaCha20-Poly1305 armed (HAP DataStream-Output connID=%" PRIu64 ")", sconn_id);
                } else if (ap->has_base_aes) {
                    setup_video_aes_ctr(ap, sconn_id);
                } else {
                    wc_log("AirPlay SETUP video rejected: no valid cipher negotiated (et=%" PRIu64 " hap=%d)",
                           ap->session_et, ap->hap.verified);
                    bpw_free(&w);
                    return -1;
                }
                int sk[3], sv[3], sc = 0;
                sk[sc] = bpw_str(&w, "type");     sv[sc++] = bpw_uint(&w, 110);
                sk[sc] = bpw_str(&w, "dataPort"); sv[sc++] = bpw_uint(&w, ap->video_port);
                if (has_conn_id) {
                    sk[sc] = bpw_str(&w, "streamConnectionID"); sv[sc++] = bpw_uint(&w, sconn_id);
                }
                ap->video_configured = 1;
                resp_streams[resp_scnt++] = bpw_dict(&w, sk, sv, sc);
            } else if (stype == 100 || stype == 101 || stype == 102 || stype == 103) { /* Audio */
                wc_aud_slot_t *slot = alloc_aud_slot(ap, stype, sconn_id);
                memset(slot, 0, sizeof *slot);
                slot->active = 1;
                slot->type = stype;
                slot->conn_id = sconn_id;
                slot->ct = (int)sct;
                slot->sr = (int)ssr;
                slot->ch = sch;
                if (ap->session_et == 1 && !ap->hap.verified && !shk) {
                    slot->cipher = WC_CIPHER_NONE;
                } else if (has_ds && shk && shk_len >= 32) {
                    memcpy(slot->dl_key, shk, 32);
                    memcpy(slot->alt_dl_key, ds_dl, 32);
                    slot->has_alt_dl = 1;
                    slot->cipher = WC_CIPHER_CHACHA20;
                } else if (shk && shk_len >= 32) {
                    memcpy(slot->dl_key, shk, 32);
                    slot->cipher = WC_CIPHER_CHACHA20;
                } else if (has_ds) {
                    memcpy(slot->dl_key, ds_dl, 32);
                    slot->cipher = WC_CIPHER_CHACHA20;
                } else if (ap->has_base_aes) {
                    slot->cipher = WC_CIPHER_AES_CTR;
                } else {
                    wc_log("AirPlay SETUP audio rejected: no valid cipher negotiated");
                    slot->active = 0;
                    bpw_free(&w);
                    return -1;
                }

                if (stype == 100 || ap->aud_sr == 0) {
                    ap->aud_ct = slot->ct;
                    ap->aud_sr = slot->sr;
                    ap->aud_ch = slot->ch;
                    ap->aud_type = slot->type;
                    ap->aud_cipher = slot->cipher;
                    memcpy(ap->aud_chacha_key, slot->dl_key, 32);
                }
                if (stype == 101 && ap->bt_audio_only == 1) {
                    wc_log("AirPlay SETUP AltAudio(type=101) armed for stock navi voice mix (sr=%d ch=%d connID=%" PRIu64 ")",
                           slot->sr, slot->ch, sconn_id);
                }

                int talk = (strcasecmp(atype, "speechRecognition") == 0 || strcasecmp(atype, "telephony") == 0);
                int generic = (!atype[0] || strcasecmp(atype, "default") == 0 || strcasecmp(atype, "compatibility") == 0);
                if (ap->bt_audio_only == 0 && stype == 100 && (talk || (generic && (s_input || (s_dport > 0 && s_dport <= 65535))))) {
                    if (s_dport > 0 && s_dport <= 65535) ap->mic_peer_port = (uint16_t)s_dport;
                    else if (ap->mic_peer_port == 0) ap->mic_peer_port = ap->audio_port;
                    ap->mic_cipher = slot->cipher;
                    ap->mic_conn_id = sconn_id;
                    ap->mic_sr = slot->sr;
                    ap->mic_ch = slot->ch;
                    ap->mic_pt = (uint8_t)(stype & 0x7F);
                    ap->mic_rtp_seq = 0;
                    ap->mic_rtp_ts = 0;
                    ap->mic_nonce_cnt = 0;
                    ap->mic_pkt_cnt = 0;
                    ap->mic_rs_pos = 0;
                    ap->mic_rs_last = 0;
                    ap->mic_frame = lpcm_mic_frame(slot->sr, slot->ch, s_fpp);
                    ap->mic_pend_n = 0;
                    if (has_ds) {
                        /* Dedicated DataStream-Input-Encryption-Key for accessory->iOS mic RTP! */
                        memcpy(ap->mic_chacha_key, ds_ul, 32);
                    } else if (shk && shk_len >= 32) {
                        memcpy(ap->mic_chacha_key, shk, 32);
                    }
                    ap->mic_active = 1;
                    wc_log("AirPlay wired MIC UPLINK armed (audioType='%s' peer_port=%u sr=%d ch=%d frame=%d hap_ds=%d)",
                           atype, ap->mic_peer_port, ap->mic_sr, ap->mic_ch, ap->mic_frame, has_ds);
                    if (ap->mic_ctl_fn) ap->mic_ctl_fn(ap->mic_ctl_ctx, 1, 16000);
                }
                int sk[4], sv[4], sc = 0;
                sk[sc] = bpw_str(&w, "type");        sv[sc++] = bpw_uint(&w, stype);
                sk[sc] = bpw_str(&w, "dataPort");    sv[sc++] = bpw_uint(&w, ap->audio_port);
                sk[sc] = bpw_str(&w, "controlPort"); sv[sc++] = bpw_uint(&w, ap->audio_ctrl_port);
                if (has_conn_id) {
                    sk[sc] = bpw_str(&w, "streamConnectionID"); sv[sc++] = bpw_uint(&w, sconn_id);
                }
                resp_streams[resp_scnt++] = bpw_dict(&w, sk, sv, sc);
            }
        }
        int s_out = bpw_array(&w, resp_streams, resp_scnt);
        int tk = bpw_str(&w, "streams");
        int top = bpw_dict(&w, &tk, &s_out, 1);
        if (bpw_finish(&w, top) == 0) {
            wc_log("AirPlay RTSP SETUP Phase-2 -> bplist00 (%uB, %d streams)", (unsigned)w.body.n, resp_scnt);
            rc = rtsp_send_resp(ap, is_event, is_http, cseq, "application/x-apple-binary-plist", w.body.p, w.body.n);
        }
    } else {
        int tk[2], tv[2];
        tk[0] = bpw_str(&w, "eventPort");  tv[0] = bpw_uint(&w, ap->event_port);
        tk[1] = bpw_str(&w, "timingPort"); tv[1] = bpw_uint(&w, ap->timing_port);
        int top = bpw_dict(&w, tk, tv, 2);
        if (bpw_finish(&w, top) == 0) {
            wc_log("AirPlay RTSP SETUP Phase-1 -> bplist00 (%uB, event=%u timing=%u)",
                   (unsigned)w.body.n, ap->event_port, ap->timing_port);
            rc = rtsp_send_resp(ap, is_event, is_http, cseq, "application/x-apple-binary-plist", w.body.p, w.body.n);
        }
    }
    bpw_free(&w);
    return rc;
}

static int handle_teardown_req(wc_airplay_t *ap, int is_event, int is_http, const char *cseq,
                               const uint8_t *body, size_t blen)
{
    bp_t bp;
    int partial = 0, video_down = 0, main_audio_down = 0;
    if (body && blen >= 40 && bp_init(&bp, body, blen) == 0) {
        uint64_t s_arr = 0, scnt = 0;
        size_t epos = 0;
        if (bp_dict_find(&bp, bp.top_obj, "streams", &s_arr) == 0 &&
            bp_array_info(&bp, s_arr, &epos, &scnt) == 0 && scnt > 0) {
            partial = 1;
            for (uint64_t i = 0; i < scnt; i++) {
                uint64_t sd = bp_rd_be(bp.buf + epos + (size_t)i * bp.ref_sz, bp.ref_sz);
                uint64_t stype = 0, sconn_id = 0, v = 0;
                int has_cid = (bp_dict_find(&bp, sd, "streamConnectionID", &v) == 0 && bp_get_uint(&bp, v, &sconn_id) == 0);
                if (bp_dict_find(&bp, sd, "type", &v) == 0) bp_get_uint(&bp, v, &stype);
                if (stype == 110) video_down = 1;
                if (stype == 100 && (!has_cid || sconn_id == ap->mic_conn_id)) main_audio_down = 1;
                for (int k = 0; k < 4; k++) {
                    if (!ap->aud_slots[k].active) continue;
                    if ((has_cid && ap->aud_slots[k].conn_id == sconn_id) ||
                        (!has_cid && ap->aud_slots[k].type == stype)) {
                        ap->aud_slots[k].active = 0;
                    }
                }
            }
        }
    }
    if (main_audio_down && ap->mic_active) {
        ap->mic_active = 0;
        if (ap->mic_ctl_fn) ap->mic_ctl_fn(ap->mic_ctl_ctx, 0, 0);
        wc_log("AirPlay RTSP partial TEARDOWN (type=100 audio/mic stopped, video remains active)");
    }
    if (!partial || video_down) {
        ap->video_configured = 0;
        if (!partial) {
            ap->streaming = 0;
            ap->ctrl_recording = 0;
            ap->record_ms = 0;
            ap->req_ui_sent = 0;
            memset(ap->aud_slots, 0, sizeof ap->aud_slots);
            if (ap->mic_active) {
                ap->mic_active = 0;
                if (ap->mic_ctl_fn) ap->mic_ctl_fn(ap->mic_ctl_ctx, 0, 0);
            }
        }
        wc_log("AirPlay RTSP TEARDOWN (full=%d video=%d) -> %s", !partial, video_down,
               !partial ? "session ended" : "video stopped");
    } else if (!main_audio_down) {
        wc_log("AirPlay RTSP partial TEARDOWN ignored (alt audio stream)");
    }
    return rtsp_send_resp(ap, is_event, is_http, cseq, NULL, NULL, 0);
}

static uint64_t ntp_now64(const wc_airplay_t *ap);

/* Where each playing stream is: the phone keeps its audio clock on this. sampleTime counts on the stream's RTP clock. */
static int handle_feedback_req(wc_airplay_t *ap, int is_event, int is_http, const char *cseq)
{
    bpw_t w;
    bpw_init(&w);
    int elems[4], cnt = 0;
    uint64_t now = wc_mono_ms(), ntp = ntp_now64(ap);
    for (int i = 0; i < 4; i++) {
        const wc_aud_slot_t *sl = &ap->aud_slots[i];
        if (!sl->active) continue;
        int k[6], v[6], n = 0;
        k[n] = bpw_str(&w, "type");       v[n++] = bpw_uint(&w, sl->type);
        k[n] = bpw_str(&w, "sampleRate"); v[n++] = bpw_uint(&w, (uint64_t)sl->sr);
        if (sl->started) {
            uint64_t el = now - sl->origin_ms;
            el = (el > WC_AUD_PLAYOUT_MS) ? el - WC_AUD_PLAYOUT_MS : 0;
            uint32_t st = sl->first_ts + (uint32_t)(el * (uint64_t)sl->sr / 1000U);
            k[n] = bpw_str(&w, "streamConnectionID"); v[n++] = bpw_uint(&w, sl->conn_id);
            k[n] = bpw_str(&w, "timestamp");          v[n++] = bpw_uint(&w, ntp);
            k[n] = bpw_str(&w, "timestampRawNs");     v[n++] = bpw_uint(&w, now * 1000000ULL);
            k[n] = bpw_str(&w, "sampleTime");         v[n++] = bpw_uint(&w, st);
        }
        elems[cnt++] = bpw_dict(&w, k, v, n);
    }
    int arr = bpw_array(&w, elems, cnt);
    int tk = bpw_str(&w, "streams");
    int top = bpw_dict(&w, &tk, &arr, 1);
    int rc = -1;
    if (bpw_finish(&w, top) == 0) {
        rc = rtsp_send_resp(ap, is_event, is_http, cseq, "application/x-apple-binary-plist", w.body.p, w.body.n);
    }
    bpw_free(&w);
    return rc;
}

static int handle_rtsp_msg(wc_airplay_t *ap, int is_event,
                           const char *hdr, const uint8_t *body, size_t blen,
                           int *out_arm_hap_transient, int *out_arm_hap_verify)
{
    if (out_arm_hap_transient) *out_arm_hap_transient = 0;
    if (out_arm_hap_verify)    *out_arm_hap_verify = 0;
    const char *eol = strstr(hdr, "\r\n");
    char line0[128];
    size_t l0 = eol ? (size_t)(eol - hdr) : strlen(hdr);
    if (l0 >= sizeof line0) l0 = sizeof(line0) - 1;
    memcpy(line0, hdr, l0); line0[l0] = 0;

    char cseq[32], req_ctype[96], hkp_s[32], ua_s[96];
    extract_hdr_val_ci(hdr, "CSeq:", cseq, sizeof cseq);
    extract_hdr_val_ci(hdr, "Content-Type:", req_ctype, sizeof req_ctype);
    extract_hdr_val_ci(hdr, "X-Apple-HKP:", hkp_s, sizeof hkp_s);
    extract_hdr_val_ci(hdr, "User-Agent:", ua_s, sizeof ua_s);

    if (strncmp(hdr, "RTSP/1.", 7) == 0 || strncmp(hdr, "HTTP/1.", 7) == 0) {
        wc_log("AirPlay %s RX RESP [%s] cseq=%s blen=%u enc=%d",
               is_event ? "EVT(:7001)" : "CTRL(:7000)", line0,
               cseq[0] ? cseq : "-", (unsigned)blen,
               is_event ? ap->hap.event_ch.active : ap->hap.ctrl_ch.active);
        if (body && blen >= 40) dump_plist("RESP", body, blen);
        return 0;
    }

    int is_http = (eol && (size_t)(eol - hdr) >= 8 && strstr(hdr, "HTTP/1.") && strstr(hdr, "HTTP/1.") < eol);
    int hkp_val = hkp_s[0] ? atoi(hkp_s) : -1;

    /* Log request line + non-secret diagnostic headers (skip noisy /feedback spam) */
    if (strncmp(hdr, "POST /feedback", 14) != 0) {
        wc_log("AirPlay %s RX [%s] cseq=%s blen=%u ctype='%s' hkp='%s' ua='%s' enc=%d",
               is_event ? "EVT(:7001)" : "CTRL(:7000)", line0,
               cseq[0] ? cseq : "-", (unsigned)blen, req_ctype, hkp_s, ua_s,
               is_event ? ap->hap.event_ch.active : ap->hap.ctrl_ch.active);
    }

    if (strncmp(hdr, "POST /pair-setup", 16) == 0) {
        wc_buf_t resp = { NULL, 0, 0 };
        int arm = 0;
        int hrc = wc_hap_handle_pair_setup(&ap->hap, ap->rng_inited ? &ap->drbg : NULL,
                                           hkp_val, body, blen, &resp, &arm);
        const char *ct_out = req_ctype[0] ? req_ctype : "application/octet-stream";
        int src = (hrc == 0)
                ? rtsp_send_resp(ap, is_event, is_http, cseq, ct_out, resp.p, resp.n)
                : -1;
        wc_buf_free(&resp);
        if (src == 0 && arm && out_arm_hap_transient) *out_arm_hap_transient = 1;
        return src;
    }

    if (strncmp(hdr, "POST /pair-verify", 17) == 0) {
        wc_buf_t resp = { NULL, 0, 0 };
        int arm = 0;
        int hrc = wc_hap_handle_pair_verify(&ap->hap, ap->rng_inited ? &ap->drbg : NULL,
                                            body, blen, &resp, &arm);
        const char *ct_out = req_ctype[0] ? req_ctype : "application/octet-stream";
        int src = (hrc == 0)
                ? rtsp_send_resp(ap, is_event, is_http, cseq, ct_out, resp.p, resp.n)
                : -1;
        wc_buf_free(&resp);
        if (src == 0 && arm && out_arm_hap_verify) *out_arm_hap_verify = 1;
        return src;
    }

    if (strncmp(hdr, "POST /pair-pin-start", 20) == 0) {
        return rtsp_send_resp(ap, is_event, is_http, cseq, NULL, NULL, 0);
    }

    if (strncmp(hdr, "GET /info", 9) == 0) {
        return handle_get_info(ap, is_event, is_http, cseq);
    }

    if (strncmp(hdr, "POST /auth-setup", 16) == 0) {
        /* Real Apple MFi-SAP 2.0C Handshake (works both plaintext & inside HAP encrypted channel; isolated from HAP secret!) */
        uint8_t resp[2560];
        size_t rlen = 0;
        wc_log("AirPlay POST /auth-setup RX blen=%u flag=0x%02x", (unsigned)blen, (body && blen) ? body[0] : 0xFF);
        if (ap->mfi && wc_mfi_is_ready(ap->mfi) && body && blen >= 33) {
            const uint8_t *cli_pub = body + 1;
            uint8_t my_pub[32];
            if (sap_x25519_exchange(ap, cli_pub, my_pub) == 0) {
                uint8_t pub_cat[64];
                memcpy(pub_cat, my_pub, 32);
                memcpy(pub_cat + 32, cli_pub, 32);
                uint8_t sha1_20[20];
                mbedtls_sha1_ret(pub_cat, sizeof pub_cat, sha1_20);

                uint8_t cert[2048], sig[256], enc_sig[256];
                size_t clen = 0, slen = 0;
                if (wc_mfi_get_cert(ap->mfi, cert, sizeof cert, &clen) == 0 &&
                    wc_mfi_sign_challenge(ap->mfi, sha1_20, 20, sig, sizeof sig, &slen) == 0 &&
                    40 + clen + slen <= sizeof resp) {
                    uint8_t kbuf[7 + 32], ibuf[6 + 32], kh[20], ih[20];
                    memcpy(kbuf, "AES-KEY", 7); memcpy(kbuf + 7, ap->sap_shared_secret, 32);
                    memcpy(ibuf, "AES-IV",  6); memcpy(ibuf + 6, ap->sap_shared_secret, 32);
                    mbedtls_sha1_ret(kbuf, sizeof kbuf, kh);
                    mbedtls_sha1_ret(ibuf, sizeof ibuf, ih);

                    mbedtls_aes_setkey_enc(&ap->sap_aes, kh, 128);
                    memcpy(ap->sap_iv, ih, 16);
                    memset(ap->sap_stream_blk, 0, sizeof ap->sap_stream_blk);
                    ap->sap_nc_off = 0;
                    mbedtls_aes_crypt_ctr(&ap->sap_aes, slen, &ap->sap_nc_off,
                                          ap->sap_iv, ap->sap_stream_blk, sig, enc_sig);
                    ap->mfi_sap_ready = 1;
                    ap->encrypted = 1;

                    memcpy(resp, my_pub, 32);
                    wr_be32(resp + 32, (uint32_t)clen);
                    memcpy(resp + 36, cert, clen);
                    wr_be32(resp + 36 + clen, (uint32_t)slen);
                    memcpy(resp + 40 + clen, enc_sig, slen);
                    rlen = 40 + clen + slen;
                    wc_log("AirPlay POST /auth-setup OK (MFi-SAP SHA1+AES-CTR cert=%u sig=%u)", (unsigned)clen, (unsigned)slen);
                } else {
                    wc_log("AirPlay POST /auth-setup FAILED: MFi chip cert/sign error");
                }
            }
        }
        if (rlen == 0) {
            return rtsp_send_status_ex(ap, is_event, is_http, 500, "Internal Server Error", cseq, NULL, NULL, NULL, 0);
        }
        return rtsp_send_resp(ap, is_event, is_http, cseq, "application/octet-stream", resp, rlen);
    }

    if (strncmp(hdr, "SETUP ", 6) == 0) {
        return handle_setup_req(ap, is_event, is_http, cseq, body, blen);
    }

    if (strncmp(hdr, "RECORD ", 7) == 0) {
        ap->ctrl_recording = 1;
        if (ap->record_ms == 0) ap->record_ms = wc_mono_ms();
        if (!ap->streaming) {
            ap->streaming = 1;
            wc_log("AirPlay RTSP RECORD -> phase 8 (streaming) carplay connected (video_configured=%d)",
                   ap->video_configured);
        }
        return rtsp_send_resp(ap, is_event, is_http, cseq, NULL, NULL, 0);
    }

    if (strncmp(hdr, "TEARDOWN ", 9) == 0) {
        return handle_teardown_req(ap, is_event, is_http, cseq, body, blen);
    }

    if (strncmp(hdr, "POST /feedback", 14) == 0) {
        return handle_feedback_req(ap, is_event, is_http, cseq);
    }

    if (strncmp(hdr, "POST /command", 13) == 0) {
        bp_t bp;
        char ctype_s[64] = "";
        if (body && blen >= 40 && bp_init(&bp, body, blen) == 0) {
            uint64_t tv = 0, pv = 0, rv = 0;
            if (bp_dict_find(&bp, bp.top_obj, "type", &tv) == 0) bp_get_str(&bp, tv, ctype_s, sizeof ctype_s);
            dump_plist("CMD", body, blen);
            if (strcmp(ctype_s, "modesChanged") == 0 &&
                bp_dict_find(&bp, bp.top_obj, "params", &pv) == 0 &&
                bp_dict_find(&bp, pv, "resources", &rv) == 0) {
                size_t epos = 0; uint64_t rcnt = 0;
                if (bp_array_info(&bp, rv, &epos, &rcnt) == 0) {
                    for (uint64_t i = 0; i < rcnt; i++) {
                        uint64_t rd = bp_rd_be(bp.buf + epos + (size_t)i * bp.ref_sz, bp.ref_sz);
                        uint64_t rid = 0, ent = 0, kv = 0;
                        if (bp_dict_find(&bp, rd, "resourceID", &kv) == 0 && bp_get_uint(&bp, kv, &rid) == 0 && rid == 1) {
                            if (bp_dict_find(&bp, rd, "entity", &kv) == 0 && bp_get_uint(&bp, kv, &ent) == 0) {
                                ap->screen_owner_entity = (int)ent;
                                wc_log("AirPlay modesChanged: screen(res=1) entity=%" PRIu64, ent);
                            }
                        }
                    }
                }
            }
        }
        if (strcmp(ctype_s, "requestUI") == 0) {
            wc_log("AirPlay POST /command RX type='requestUI' -> dongle command 3");
        } else {
            wc_log("AirPlay POST /command RX type='%s' blen=%u", ctype_s, (unsigned)blen);
        }
        /* Always reply with valid empty bplist00 dictionary {} (AIS CarPlay requirement) */
        bpw_t cw;
        bpw_init(&cw);
        int ctop = bpw_dict(&cw, NULL, NULL, 0);
        int crc = (bpw_finish(&cw, ctop) == 0)
                ? rtsp_send_resp(ap, is_event, is_http, cseq, "application/x-apple-binary-plist", cw.body.p, cw.body.n)
                : -1;
        bpw_free(&cw);
        return crc;
    }

    if (strncmp(hdr, "POST /audioMode", 15) == 0 ||
        strncmp(hdr, "SET_PARAMETER ", 14) == 0 ||
        strncmp(hdr, "FLUSH ", 6) == 0) {
        return rtsp_send_resp(ap, is_event, is_http, cseq, NULL, NULL, 0);
    }

    if (strncmp(hdr, "GET_PARAMETER ", 14) == 0) {
        if (body && blen > 0 && memmem(body, blen, "volume", 6) != NULL) {
            const char *vresp = "volume: 0.000000\r\n";
            return rtsp_send_resp(ap, is_event, is_http, cseq, "text/parameters",
                                  (const uint8_t *)vresp, strlen(vresp));
        }
        return rtsp_send_resp(ap, is_event, is_http, cseq, NULL, NULL, 0);
    }

    if (strncmp(hdr, "OPTIONS ", 8) == 0) {
        return rtsp_send_status_ex(ap, is_event, is_http, 200, "OK", cseq, NULL,
            "Public: ANNOUNCE, SETUP, RECORD, PAUSE, FLUSH, TEARDOWN, OPTIONS, GET_PARAMETER, SET_PARAMETER, POST, GET\r\n",
            NULL, 0);
    }

    /* Honest 501 Not Implemented for /fp-setup or unknown endpoints (no raw hex body leak!) */
    if (body && blen >= 40) dump_plist("UNSUP", body, blen);
    wc_log("AirPlay RTSP UNSUPPORTED request [%s] blen=%u -> returning 501", line0, (unsigned)blen);
    return rtsp_send_status_ex(ap, is_event, is_http, 501, "Not Implemented", cseq, NULL, NULL, NULL, 0);
}

static int drain_plaintext_rtsp_buf(wc_airplay_t *ap, int is_event, wc_buf_t *rb)
{
    while (rb->n >= 4) {
        if (!is_event && !ap->hap.ctrl_ch.active && ap->hap.await_m5_or_transient) {
            int pr = wc_hap_try_promote_transient_after_m4(&ap->hap, rb->p, rb->n);
            if (pr < 0) { rb->n = 0; return -1; }
            if (pr == 1) return 0; /* Wait for remaining bytes of encrypted frame #0 */
            if (pr == 2) {
                /* Promoted to encrypted control! Move remaining ciphertext bytes out of rb into decrypt_feed */
                wc_buf_t tail = *rb;
                rb->p = NULL; rb->n = 0; rb->cap = 0;
                int drc = wc_hap_chan_decrypt_feed(&ap->hap.ctrl_ch, "ctrl(:7000)", tail.p, tail.n, rb);
                wc_buf_free(&tail);
                if (drc != 0) return -1;
                continue;
            }
        }

        uint8_t *end = NULL;
        for (size_t i = 0; i + 3 < rb->n; i++) {
            if (rb->p[i] == '\r' && rb->p[i + 1] == '\n' &&
                rb->p[i + 2] == '\r' && rb->p[i + 3] == '\n') {
                end = rb->p + i;
                break;
            }
        }
        if (!end) {
            if (rb->n > 32768) { rb->n = 0; return -1; }
            break;
        }
        size_t hlen = (size_t)(end - rb->p) + 4;
        char *hstr = malloc(hlen + 1);
        if (!hstr) return -1;
        memcpy(hstr, rb->p, hlen);
        hstr[hlen] = 0;

        char cl_s[32];
        extract_hdr_val_ci(hstr, "Content-Length:", cl_s, sizeof cl_s);
        size_t blen = cl_s[0] ? (size_t)strtoul(cl_s, NULL, 10) : 0;
        if (blen > MAX_PLIST_LEN) { free(hstr); wc_buf_drop(rb, rb->n); return -1; }
        if (rb->n < hlen + blen) { free(hstr); break; }

        int arm_trans = 0, arm_ver = 0;
        int rc = handle_rtsp_msg(ap, is_event, hstr, rb->p + hlen, blen, &arm_trans, &arm_ver);
        free(hstr);
        wc_buf_drop(rb, hlen + blen);
        if (rc != 0) return rc;

        /* Switch channel to HAP ChaCha20-Poly1305 AFTER sending plaintext M4 response,
         * and feed any coalesced encrypted bytes already sitting in rb! */
        if (!is_event && (arm_trans || arm_ver)) {
            if (arm_trans) {
                wc_hap_arm_session(&ap->hap, ap->hap.srp_K, 64, "transient-M4");
                memset(ap->hap.srp_K, 0, sizeof ap->hap.srp_K);
            } else {
                wc_hap_arm_session(&ap->hap, ap->hap.pv_shared, 32, "pair-verify-M4");
                memset(ap->hap.pv_shared, 0, sizeof ap->hap.pv_shared);
            }
            ap->encrypted = 1;
            if (rb->n > 0) {
                wc_buf_t tail = *rb;
                rb->p = NULL; rb->n = 0; rb->cap = 0;
                if (wc_hap_chan_decrypt_feed(&ap->hap.ctrl_ch, "ctrl(:7000)", tail.p, tail.n, rb) != 0) {
                    wc_buf_free(&tail);
                    return -1;
                }
                wc_buf_free(&tail);
            }
        }
    }
    return 0;
}

int wc_airplay_on_rtsp_data(wc_airplay_t *ap, const uint8_t *data, size_t len)
{
    if (!ap || !data || !len) return 0;
    if (ap->hap.ctrl_ch.active) {
        if (wc_hap_chan_decrypt_feed(&ap->hap.ctrl_ch, "ctrl(:7000)", data, len, &ap->rx_buf) != 0)
            return -1;
    } else {
        if (wc_buf_put(&ap->rx_buf, data, len) != 0)
            return -1;
    }
    return drain_plaintext_rtsp_buf(ap, 0, &ap->rx_buf);
}

int wc_airplay_on_event_data(wc_airplay_t *ap, const uint8_t *data, size_t len)
{
    if (!ap || !data || !len) return 0;
    if (ap->hap.event_ch.active) {
        if (wc_hap_chan_decrypt_feed(&ap->hap.event_ch, "event(:7001)", data, len, &ap->event_rx_buf) != 0)
            return -1;
    } else {
        if (wc_buf_put(&ap->event_rx_buf, data, len) != 0)
            return -1;
    }
    return drain_plaintext_rtsp_buf(ap, 1, &ap->event_rx_buf);
}

/* ---------- Video Packet Decrypt + AVCC -> Annex-B + AUD ---------- */
static int parse_avcc_sps_pps(wc_airplay_t *ap, const uint8_t *raw_pay, size_t payload_sz)
{
    if (payload_sz == 0) return 0; /* Codex: zero-length codec notification allowed */
    if (payload_sz < 7 || raw_pay[0] != 1) return -1;
    ap->sps_pps.n = 0;
    size_t o = 5;
    uint8_t nsps = raw_pay[o++] & 0x1F;
    for (uint8_t i = 0; i < nsps && o + 2 <= payload_sz; i++) {
        uint16_t sl = rd_be16(raw_pay + o); o += 2;
        if (o + sl > payload_sz) return -1;
        if (wc_buf_put(&ap->sps_pps, ANNEXB_SC, 4) != 0 ||
            wc_buf_put(&ap->sps_pps, raw_pay + o, sl) != 0) return -1;
        o += sl;
    }
    if (o < payload_sz) {
        uint8_t npps = raw_pay[o++];
        for (uint8_t i = 0; i < npps && o + 2 <= payload_sz; i++) {
            uint16_t pl = rd_be16(raw_pay + o); o += 2;
            if (o + pl > payload_sz) return -1;
            if (wc_buf_put(&ap->sps_pps, ANNEXB_SC, 4) != 0 ||
                wc_buf_put(&ap->sps_pps, raw_pay + o, pl) != 0) return -1;
            o += pl;
        }
    }
    wc_log("AirPlay video SPS/PPS cached (%u Annex-B bytes)", (unsigned)ap->sps_pps.n);
    return 0;
}

static int try_vid_chacha_decrypt(wc_airplay_t *ap, const uint8_t *hdr128,
                                  const uint8_t *raw_pay, size_t payload_sz,
                                  uint8_t *dec_out, int advance_on_ok)
{
    if (payload_sz <= 16) return -1;
    size_t pay_len = payload_sz - 16;
    uint8_t nonce[12] = { 0 };
    uint64_t c = ap->vid_chacha_cnt;
    for (int i = 0; i < 8; i++) nonce[4 + i] = (uint8_t)((c >> (8 * i)) & 0xFF);

    mbedtls_chachapoly_context cc;
    mbedtls_chachapoly_init(&cc);
    int drc = (mbedtls_chachapoly_setkey(&cc, ap->vid_chacha_key) == 0)
            ? mbedtls_chachapoly_auth_decrypt(&cc, pay_len, nonce, hdr128, 128,
                                              raw_pay + pay_len, raw_pay, dec_out)
            : -1;
    if (drc != 0 && !ap->vid_key_locked && ap->has_vid_alt_key) {
        if (mbedtls_chachapoly_setkey(&cc, ap->vid_alt_chacha_key) == 0 &&
            mbedtls_chachapoly_auth_decrypt(&cc, pay_len, nonce, hdr128, 128,
                                            raw_pay + pay_len, raw_pay, dec_out) == 0) {
            memcpy(ap->vid_chacha_key, ap->vid_alt_chacha_key, 32);
            ap->vid_key_locked = 1;
            drc = 0;
            wc_log("AirPlay video auto-locked alternate shk ChaCha20 key on first packet");
        }
    } else if (drc == 0 && !ap->vid_key_locked) {
        ap->vid_key_locked = 1;
    }
    mbedtls_chachapoly_free(&cc);
    if (drc == 0 && advance_on_ok) ap->vid_chacha_cnt++;
    return drc;
}

int wc_airplay_on_video_packet(wc_airplay_t *ap, const uint8_t *pkt, size_t len)
{
    if (!ap || len < 128) return -1;
    uint32_t payload_sz = rd_le32(pkt + 0);
    uint8_t opcode = pkt[4];
    if ((size_t)payload_sz > len - 128) return -1;
    const uint8_t *raw_pay = pkt + 128;

    if (opcode == 1) {
        if (parse_avcc_sps_pps(ap, raw_pay, payload_sz) == 0) return 0;
        /* Opus fallback: if SPS/PPS is AEAD-encrypted, decrypt and advance counter only on tag match */
        if (ap->vid_cipher == WC_CIPHER_CHACHA20 && payload_sz > 16) {
            uint8_t *tmp = malloc(payload_sz - 16);
            if (!tmp) return -1;
            int rc = -1;
            if (try_vid_chacha_decrypt(ap, pkt, raw_pay, payload_sz, tmp, 1) == 0) {
                rc = parse_avcc_sps_pps(ap, tmp, payload_sz - 16);
            }
            free(tmp);
            return rc;
        }
        return -1;
    }

    if (opcode == 0 && payload_sz > 4) {
        uint8_t *dec_buf = NULL;
        const uint8_t *pay = raw_pay;
        size_t pay_len = payload_sz;

        if (ap->vid_cipher == WC_CIPHER_AES_CTR) {
            dec_buf = malloc(payload_sz);
            if (!dec_buf) return -1;
            mbedtls_aes_crypt_ctr(&ap->vid_aes, payload_sz, &ap->vid_nc_off,
                                  ap->vid_iv, ap->vid_stream_blk, raw_pay, dec_buf);
            pay = dec_buf;
        } else if (ap->vid_cipher == WC_CIPHER_CHACHA20) {
            if (payload_sz <= 16) return -1;
            pay_len = payload_sz - 16;
            dec_buf = malloc(pay_len);
            if (!dec_buf) return -1;
            if (try_vid_chacha_decrypt(ap, pkt, raw_pay, payload_sz, dec_buf, 1) != 0) {
                if (++ap->vid_bad_nal_logs <= 5)
                    wc_log("AirPlay video ChaCha20 auth_decrypt FAILED (sz=%u cnt=%" PRIu64 ")",
                           payload_sz, ap->vid_chacha_cnt);
                free(dec_buf);
                return -1;
            }
            pay = dec_buf;
        }

        size_t o = 0;
        int valid_nals = 0, is_idr = 0;
        while (pay_len - o >= 4) {
            uint32_t nl = rd_be32(pay + o); o += 4;
            if (nl == 0 || nl > pay_len - o) { valid_nals = 0; break; }
            uint8_t nt = pay[o] & 0x1F;
            if (nt == 0 || nt > 23) { valid_nals = 0; break; }
            if (nt == 5) is_idr = 1;
            valid_nals++;
            o += nl;
        }
        if (valid_nals == 0 || o != pay_len) {
            if (++ap->vid_bad_nal_logs <= 5) {
                wc_log("AirPlay video invalid AVCC after decrypt (cipher=%d flags=0x%02x len=%u head=%02x %02x %02x %02x %02x %02x %02x %02x)",
                       (int)ap->vid_cipher, pkt[5], (unsigned)pay_len,
                       pay_len > 0 ? pay[0] : 0, pay_len > 1 ? pay[1] : 0,
                       pay_len > 2 ? pay[2] : 0, pay_len > 3 ? pay[3] : 0,
                       pay_len > 4 ? pay[4] : 0, pay_len > 5 ? pay[5] : 0,
                       pay_len > 6 ? pay[6] : 0, pay_len > 7 ? pay[7] : 0);
            }
            free(dec_buf);
            return -1;
        }

        wc_buf_t out = { NULL, 0, 0 };
        if (is_idr && ap->sps_pps.n > 0) {
            if (wc_buf_put(&out, ap->sps_pps.p, ap->sps_pps.n) != 0) { wc_buf_free(&out); free(dec_buf); return -1; }
        }
        o = 0;
        while (pay_len - o >= 4) {
            uint32_t nl = rd_be32(pay + o); o += 4;
            if (wc_buf_put(&out, ANNEXB_SC, 4) != 0 ||
                wc_buf_put(&out, pay + o, nl) != 0) { wc_buf_free(&out); free(dec_buf); return -1; }
            o += nl;
        }
        if (out.n > 0 && wc_buf_put(&out, H264_AUD, sizeof H264_AUD) == 0 && ap->video_fn) {
            uint64_t now_v = wc_mono_ms();
            if (++ap->vid_frame_cnt == 1) {
                wc_log("AirPlay video FIRST valid H.264 frame emitted! (bytes=%u idr=%d flags=0x%02x cipher=%d)",
                       (unsigned)out.n, is_idr, pkt[5], (int)ap->vid_cipher);
                ap->vid_stat_last_ms = now_v;
            }
            ap->vid_stat_frames++;
            if (is_idr) ap->vid_stat_idr++;
            ap->vid_stat_bytes += (uint64_t)out.n;
            if ((uint32_t)out.n > ap->vid_stat_max_frame) ap->vid_stat_max_frame = (uint32_t)out.n;
            if (ap->vid_stat_last_ms != 0 && (now_v - ap->vid_stat_last_ms >= 5000ULL)) {
                wc_log("AirPlay video stats (5s): frames=%u idr=%u bytes=%llu max_frame=%u total=%u aud_pkts=%u",
                       ap->vid_stat_frames, ap->vid_stat_idr, (unsigned long long)ap->vid_stat_bytes,
                       ap->vid_stat_max_frame, ap->vid_frame_cnt, ap->aud_pkt_cnt);
                ap->vid_stat_frames = 0;
                ap->vid_stat_idr = 0;
                ap->vid_stat_bytes = 0;
                ap->vid_stat_max_frame = 0;
                ap->vid_stat_last_ms = now_v;
            }
            ap->video_fn(ap->video_ctx, out.p, out.n, is_idr);
        }
        wc_buf_free(&out);
        free(dec_buf);
        return 0;
    }

    if (opcode != 2 && opcode != 5) {
        if (++ap->vid_bad_nal_logs <= 5) {
            wc_log("AirPlay video unknown opcode=0x%02x flags=0x%02x sz=%u", opcode, pkt[5], payload_sz);
        }
    }
    return 0;
}

int wc_airplay_on_video_data(wc_airplay_t *ap, const uint8_t *data, size_t len)
{
    if (!ap || !data || !len) return 0;
    if (wc_buf_put(&ap->vid_rx_buf, data, len) != 0) {
        ap->vid_rx_buf.n = 0;
        return -1;
    }
    while (ap->vid_rx_buf.n >= 128) {
        uint32_t payload_sz = rd_le32(ap->vid_rx_buf.p + 0);
        if (payload_sz > MAX_VIDEO_FRAME) {
            ap->vid_rx_buf.n = 0;
            return -1;
        }
        size_t need = 128 + (size_t)payload_sz;
        if (ap->vid_rx_buf.n < need) break;
        int rc = wc_airplay_on_video_packet(ap, ap->vid_rx_buf.p, need);
        wc_buf_drop(&ap->vid_rx_buf, need);
        if (rc < 0) return rc;
    }
    return 0;
}

/* ---------- UDP Audio (:7012) Multi-Slot Decrypt, Wired Mic RTP Uplink, & Wall-Clock NTP (:7013) ---------- */
/* LPCM is big-endian on the wire, ALSA gets little-endian. Mono at 32k and up (alerts) becomes stereo, so that the
 * sink keeps running between music and alerts. Takes over nothing: pcm stays the caller's. */
static void deliver_lpcm(wc_airplay_t *ap, const uint8_t *pcm, size_t len, int sr, int ch)
{
    int up = (ch == 1 && sr >= 32000);
    size_t n = len / 2;
    if (n == 0) return;
    uint8_t *out = malloc(n * (up ? 4U : 2U));
    if (!out) return;
    for (size_t i = 0; i < n; i++) {
        uint8_t lo = pcm[2 * i + 1], hi = pcm[2 * i];
        if (up) {
            out[4 * i] = lo; out[4 * i + 1] = hi; out[4 * i + 2] = lo; out[4 * i + 3] = hi;
        } else {
            out[2 * i] = lo; out[2 * i + 1] = hi;
        }
    }
    ap->aud_sr = sr;
    ap->aud_ch = up ? 2 : ch;
    ap->audio_fn(ap->audio_ctx, out, n * (up ? 4U : 2U));
    free(out);
}

void wc_airplay_on_audio_udp(wc_airplay_t *ap, uint16_t sport, const uint8_t *data, size_t len)
{
    if (!ap || !data || len <= 12) return;
    if (ap->mic_peer_port == 0 && sport > 0) ap->mic_peer_port = sport;
    if (!ap->audio_fn || ap->bt_audio_only == 2) return;     /* bt_audio_only==2: All-BT (zero local playback) */

    const uint8_t *rtp_hdr = data;
    const uint8_t *pay = data + 12;
    size_t plen = len - 12;

    /* Try active ChaCha20-Poly1305 audio slots first (handles independent type=100 & type=101 stream keys!) */
    if (plen > 24) {
        size_t clen = plen - 24;
        uint8_t nonce[12] = { 0 };
        memcpy(nonce + 4, pay + clen + 16, 8);
        for (int i = 0; i < 4; i++) {
            wc_aud_slot_t *sl = &ap->aud_slots[i];
            if (!sl->active || sl->cipher != WC_CIPHER_CHACHA20 || sl->ct != 1) continue;
            uint8_t *dec = malloc(clen);
            if (!dec) return;
            mbedtls_chachapoly_context cc;
            mbedtls_chachapoly_init(&cc);
            int rc = (mbedtls_chachapoly_setkey(&cc, sl->dl_key) == 0)
                   ? mbedtls_chachapoly_auth_decrypt(&cc, clen, nonce, rtp_hdr + 4, 8,
                                                     pay + clen, pay, dec)
                   : -1;
            if (rc != 0 && sl->has_alt_dl) {
                if (mbedtls_chachapoly_setkey(&cc, sl->alt_dl_key) == 0 &&
                    mbedtls_chachapoly_auth_decrypt(&cc, clen, nonce, rtp_hdr + 4, 8,
                                                    pay + clen, pay, dec) == 0) {
                    memcpy(sl->dl_key, sl->alt_dl_key, 32);
                    sl->has_alt_dl = 0;
                    rc = 0;
                }
            }
            mbedtls_chachapoly_free(&cc);
            if (rc == 0) {
                uint64_t now = wc_mono_ms();
                if (!sl->started) {
                    sl->started = 1;
                    sl->first_ts = ((uint32_t)rtp_hdr[4] << 24) | ((uint32_t)rtp_hdr[5] << 16) |
                                   ((uint32_t)rtp_hdr[6] << 8) | rtp_hdr[7];
                    sl->origin_ms = now;
                }
                if (ap->bt_audio_only == 1 && sl->type != 101) {
                    /* Split BT mode: only AltAudio(101) navigation guidance plays over stock navi mix (zero BT music echo!) */
                    if (++ap->bt_sup_cnt == 1 || (ap->bt_sup_cnt % 500U) == 0) {
                        wc_log("AirPlay split-BT: suppressed type=%" PRIu64 " audio pkt #%u (keeps MainAudio on BT)",
                               sl->type, ap->bt_sup_cnt);
                    }
                    free(dec);
                    return;
                }
                if (sl->type == 101) {
                    /* Navigation/alert prompt stream preempts media slot cleanly (zero rate-thrashing / 2x concat) */
                    ap->alt_audio_until_ms = now + 300ULL;
                } else if (ap->alt_audio_until_ms != 0 && now < ap->alt_audio_until_ms) {
                    free(dec);
                    return;
                }
                if (++ap->aud_pkt_cnt == 1)
                    wc_log("AirPlay audio FIRST decrypted ChaCha20 PCM packet (%uB sr=%d ch=%d type=%" PRIu64 ")",
                           (unsigned)clen, sl->sr, sl->ch, sl->type);
                deliver_lpcm(ap, dec, clen, sl->sr, sl->ch);
                free(dec);
                return;
            }
            free(dec);
        }
    }

    if (ap->aud_ct != 1) return;
    if (ap->bt_audio_only == 1 && ap->aud_type != 101) return;
    if (ap->aud_cipher == WC_CIPHER_NONE) {
        deliver_lpcm(ap, pay, plen, ap->aud_sr, ap->aud_ch);
        return;
    }
    if (ap->aud_cipher == WC_CIPHER_AES_CTR && ap->has_base_aes) {
        uint8_t *dec = malloc(plen);
        if (!dec) return;
        memcpy(dec, pay, plen);
        size_t blk_len = plen & ~(size_t)15U;
        if (blk_len > 0) {
            mbedtls_aes_context ac;
            uint8_t iv[16];
            memcpy(iv, ap->base_aes_iv, 16);
            mbedtls_aes_init(&ac);
            mbedtls_aes_setkey_dec(&ac, ap->base_aes_key, 128);
            mbedtls_aes_crypt_cbc(&ac, MBEDTLS_AES_DECRYPT, blk_len, iv, pay, dec);
            mbedtls_aes_free(&ac);
        }
        if (++ap->aud_pkt_cnt == 1) wc_log("AirPlay audio FIRST decrypted AES PCM packet (%uB)", (unsigned)plen);
        deliver_lpcm(ap, dec, plen, ap->aud_sr, ap->aud_ch);
        free(dec);
    }
}

/* Seals one frame that already has its wire format (big-endian, negotiated rate). */
static int send_mic_frame(wc_airplay_t *ap, const uint8_t *pcm, size_t pcm_len, uint32_t frames)
{
    uint8_t pkt[1500];
    if (pcm_len == 0 || 12 + pcm_len + 24 > sizeof pkt) return -1;
    pkt[0] = 0x80;
    pkt[1] = ap->mic_pt;
    wr_be16(pkt + 2, ap->mic_rtp_seq++);
    wr_be32(pkt + 4, ap->mic_rtp_ts);
    wr_be32(pkt + 8, 0);   /* SSRC */
    ap->mic_rtp_ts += frames;

    size_t out_len = 12 + pcm_len;
    if (ap->mic_cipher == WC_CIPHER_NONE) {
        memcpy(pkt + 12, pcm, pcm_len);
    } else if (ap->mic_cipher == WC_CIPHER_CHACHA20) {
        uint8_t nonce[12] = { 0 };
        uint64_t nc = ap->mic_nonce_cnt++;
        for (int i = 0; i < 8; i++) nonce[4 + i] = (uint8_t)((nc >> (8 * i)) & 0xFF);
        mbedtls_chachapoly_context cc;
        mbedtls_chachapoly_init(&cc);
        int rc = (mbedtls_chachapoly_setkey(&cc, ap->mic_chacha_key) == 0)
               ? mbedtls_chachapoly_encrypt_and_tag(&cc, pcm_len, nonce, pkt + 4, 8,
                                                    pcm, pkt + 12, pkt + 12 + pcm_len)
               : -1;
        mbedtls_chachapoly_free(&cc);
        if (rc != 0) return -1;
        memcpy(pkt + 12 + pcm_len + 16, nonce + 4, 8);
        out_len = 12 + pcm_len + 24;
    } else if (ap->mic_cipher == WC_CIPHER_AES_CTR && ap->has_base_aes) {
        memcpy(pkt + 12, pcm, pcm_len);
        size_t blk_len = pcm_len & ~(size_t)15U;
        if (blk_len > 0) {
            mbedtls_aes_context ac;
            uint8_t iv[16];
            memcpy(iv, ap->base_aes_iv, 16);
            mbedtls_aes_init(&ac);
            mbedtls_aes_setkey_enc(&ac, ap->base_aes_key, 128);
            mbedtls_aes_crypt_cbc(&ac, MBEDTLS_AES_ENCRYPT, blk_len, iv, pcm, pkt + 12);
            mbedtls_aes_free(&ac);
        }
    }
    if (++ap->mic_pkt_cnt == 1) {
        wc_log("AirPlay wired MIC FIRST RTP packet sent (%uB -> peer:%u cipher=%d)",
               (unsigned)out_len, ap->mic_peer_port, (int)ap->mic_cipher);
    }
    return ap->udp_tx_fn(ap->udp_tx_ctx, ap->audio_port, ap->mic_peer_port, pkt, out_len);
}

/* 16 kHz S16_LE mono from the car microphone -> negotiated rate/channels, whole packets only. */
int wc_airplay_send_mic_pcm(wc_airplay_t *ap, const uint8_t *pcm, size_t pcm_len)
{
    if (!ap || !ap->udp_tx_fn || !ap->mic_active || ap->mic_peer_port == 0 || !pcm || pcm_len < 2 || pcm_len > 1280)
        return -1;
    int sr = ap->mic_sr > 0 ? ap->mic_sr : 16000;
    int ch = ap->mic_ch == 2 ? 2 : 1;
    size_t need = (size_t)ap->mic_frame * (size_t)ch * 2U;
    if (need == 0 || need > sizeof ap->mic_pend) return -1;
    size_t n = pcm_len / 2;
    /* mic_rs_pos: position of the next output sample after mic_rs_last, in 1/sr input samples (16000 per step) */
    for (size_t i = 0; i < n; i++) {
        int cur = (int16_t)(uint16_t)(pcm[2 * i] | (pcm[2 * i + 1] << 8));
        while (ap->mic_rs_pos < (uint32_t)sr) {
            int smp = (sr == 16000) ? cur
                    : ap->mic_rs_last + (int)((int64_t)(cur - ap->mic_rs_last) * (int64_t)ap->mic_rs_pos / sr);
            for (int c = 0; c < ch; c++) {
                ap->mic_pend[ap->mic_pend_n++] = (uint8_t)(((uint16_t)smp) >> 8);
                ap->mic_pend[ap->mic_pend_n++] = (uint8_t)(smp & 0xFF);
            }
            if (ap->mic_pend_n >= need) {
                ap->mic_pend_n = 0;
                if (send_mic_frame(ap, ap->mic_pend, need, (uint32_t)ap->mic_frame) != 0) return -1;
            }
            ap->mic_rs_pos += 16000U;
        }
        ap->mic_rs_pos -= (uint32_t)sr;
        ap->mic_rs_last = cur;
    }
    return 0;
}

static void get_ntp_now(uint32_t *sec_out, uint32_t *frac_out)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) == 0 && ts.tv_sec > 1577836800L) {
        *sec_out  = (uint32_t)((uint64_t)ts.tv_sec + 2208988800ULL);
        *frac_out = (uint32_t)(((uint64_t)ts.tv_nsec << 32) / 1000000000ULL);
        return;
    }
    uint64_t ms = wc_mono_ms();
    *sec_out  = (uint32_t)(ms / 1000ULL) + 2208988800U + 1704067200U;
    *frac_out = (uint32_t)(((ms % 1000ULL) << 32) / 1000ULL);
}

/* Our clock in the phone's time (offset measured from its timing responses) */
static uint64_t ntp_now64(const wc_airplay_t *ap)
{
    uint32_t sec = 0, frac = 0;
    get_ntp_now(&sec, &frac);
    return (((uint64_t)sec << 32) | frac) + (uint64_t)ap->ntp_offset;
}

static uint64_t rd_be64(const uint8_t *p)
{
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v = (v << 8) | p[i];
    return v;
}

static void wr_be64(uint8_t *p, uint64_t v)
{
    wr_be32(p, (uint32_t)(v >> 32));
    wr_be32(p + 4, (uint32_t)(v & 0xFFFFFFFFULL));
}

void wc_airplay_on_timing_udp(wc_airplay_t *ap, uint16_t sport, const uint8_t *data, size_t len)
{
    if (!ap || !ap->udp_tx_fn || !data || len < 32) return;
    if (ap->peer_timing_port == 0 && sport > 0) ap->peer_timing_port = sport;
    if ((data[1] & 0x7F) == 0x53) {
        uint64_t t4 = ntp_now64(ap);
        uint64_t t1 = rd_be64(data + 8), t2 = rd_be64(data + 16), t3 = rd_be64(data + 24);
        if (t1 == 0 || t1 != ap->timing_t1) return;
        ap->timing_t1 = 0;
        int64_t rtt = (int64_t)(t4 - t1) - (int64_t)(t3 - t2);
        if (rtt < 0 || rtt > (int64_t)1 << 31) return;   /* more than 0.5 s: useless */
        int64_t off = (int64_t)(t2 - t1) / 2 + (int64_t)(t3 - t4) / 2;
        int64_t lim = (int64_t)1 << 29;                   /* 0.125 s: step, below: follow slowly */
        int step = (!ap->ntp_synced || off > lim || off < -lim);
        ap->ntp_offset += step ? off : off / 8;
        if (!ap->ntp_synced) {
            ap->ntp_synced = 1;
            wc_log("AirPlay clock synced to the phone (rtt=%dms)", (int)((rtt * 1000) >> 32));
        }
        return;
    }
    if ((data[1] & 0x7F) != 0x52) return;
    uint8_t rep[32];
    memset(rep, 0, sizeof rep);
    rep[0] = 0x80;
    rep[1] = 0xD3;
    rep[2] = data[2]; rep[3] = data[3];
    memcpy(rep + 8, data + 24, 8);
    uint64_t t = ntp_now64(ap);
    wr_be64(rep + 16, t);
    wr_be64(rep + 24, t);
    ap->udp_tx_fn(ap->udp_tx_ctx, ap->timing_port, sport, rep, sizeof rep);
}

void wc_airplay_send_timing_req(wc_airplay_t *ap)
{
    if (!ap || !ap->udp_tx_fn || ap->peer_timing_port == 0) return;
    uint8_t req[32];
    memset(req, 0, sizeof req);
    req[0] = 0x80;
    req[1] = 0xD2;
    wr_be16(req + 2, ap->timing_seq++);
    ap->timing_t1 = ntp_now64(ap);
    wr_be64(req + 24, ap->timing_t1);
    ap->udp_tx_fn(ap->udp_tx_ctx, ap->timing_port, ap->peer_timing_port, req, sizeof req);
}

/* ---------- Outbound Real Binary-Plist CarPlay Commands strictly over Event Channel (:7001) ---------- */
static int send_bplist_command(wc_airplay_t *ap, const uint8_t *bp_body, size_t bp_len)
{
    if (!ap || (!ap->ctrl_recording && !ap->streaming) || !bp_body || !bp_len) return -1;
    /* Opus P0 #2 & Codex P2: NEVER fall back to :7000, and return -1 if :7001 is not open yet so forceKeyFrame retries! */
    if (!ap->event_open || !ap->event_tx_fn) return -1;
    char hdr[256];
    int hn = snprintf(hdr, sizeof hdr,
        "POST /command RTSP/1.0\r\nCSeq: %u\r\nContent-Type: application/x-apple-binary-plist\r\n"
        "Content-Length: %u\r\n\r\n", ++ap->ctrl_cseq, (unsigned)bp_len);
    if (hn <= 0) return -1;
    wc_buf_t pkt = { NULL, 0, 0 };
    int rc = -1;
    if (wc_buf_put(&pkt, hdr, (size_t)hn) == 0 &&
        wc_buf_put(&pkt, bp_body, bp_len) == 0) {
        rc = ap_chan_send(ap, 1, pkt.p, pkt.n);
    }
    wc_buf_free(&pkt);
    return rc;
}

static int send_hid_report(wc_airplay_t *ap, const char *dev_uuid, const uint8_t *rep, size_t rlen)
{
    /* uuid and hidReport sit next to type: inside "params" the iPhone answers 400 Bad Request */
    bpw_t w;
    bpw_init(&w);
    int tk[3], tv[3];
    tk[0] = bpw_str(&w, "type");      tv[0] = bpw_str(&w, "hidSendReport");
    tk[1] = bpw_str(&w, "uuid");      tv[1] = bpw_str(&w, dev_uuid);
    tk[2] = bpw_str(&w, "hidReport"); tv[2] = bpw_data(&w, rep, rlen);
    int top = bpw_dict(&w, tk, tv, 3);
    int rc = (bpw_finish(&w, top) == 0) ? send_bplist_command(ap, w.body.p, w.body.n) : -1;
    bpw_free(&w);
    return rc;
}

int wc_airplay_send_touch(wc_airplay_t *ap, int act, float xn, float yn)
{
    if (!ap) return -1;
    if (!(xn >= 0.0f)) xn = 0.0f;
    if (xn > 1.0f) xn = 1.0f;
    if (!(yn >= 0.0f)) yn = 0.0f;
    if (yn > 1.0f) yn = 1.0f;
    uint8_t rep[12];
    memset(rep, 0, sizeof rep);
    rep[1] = (act == 0 || act == 2 || act == 14 || act == 15) ? 1 : 0;
    wr_le16(rep + 2, (uint16_t)(xn * (float)ap->width));
    wr_le16(rep + 4, (uint16_t)(yn * (float)ap->height));
    rep[6] = 1;     /* second contact, never down */
    return send_hid_report(ap, UUID_TOUCH, rep, sizeof rep);
}

int wc_airplay_send_knob(wc_airplay_t *ap, int cmd)
{
    if (!ap) return -1;
    uint8_t zero[4] = { 0, 0, 0, 0 };
    if (cmd >= 201 && cmd <= 205) {     /* play, pause, play/pause, next, previous */
        uint8_t idx = (uint8_t)(cmd - 200);
        int mrc = send_hid_report(ap, UUID_MEDIA, &idx, 1);
        if (mrc == 0) mrc = send_hid_report(ap, UUID_MEDIA, zero, 1);
        return mrc;
    }
    uint8_t rep[4] = { 0, 0, 0, 0 };
    switch (cmd) {
    case 100: rep[3] = 0xFF; break;     /* turn left */
    case 101: rep[3] = 0x01; break;     /* turn right */
    case 110: rep[1] = 0x81; break;     /* tilt left */
    case 111: rep[1] = 0x7F; break;     /* tilt right */
    case 113: rep[2] = 0x81; break;     /* tilt up */
    case 114: rep[2] = 0x7F; break;     /* tilt down */
    case 104: rep[0] = 0x01; break;     /* push */
    case 105: break;                    /* release */
    case 106: rep[0] = 0x04; break;     /* back */
    case 200: rep[0] = 0x02; break;     /* home */
    default: return 0;
    }
    int rc = send_hid_report(ap, UUID_KNOB, rep, sizeof rep);
    if (rc == 0 && cmd != 104 && cmd != 105) rc = send_hid_report(ap, UUID_KNOB, zero, sizeof zero);
    return rc;
}

static int send_siri_action(wc_airplay_t *ap, int action)
{
    bpw_t w;
    bpw_init(&w);
    int pk = bpw_str(&w, "siriAction"), pv = bpw_uint(&w, (uint64_t)action);
    int params = bpw_dict(&w, &pk, &pv, 1);
    int tk[2], tv[2];
    tk[0] = bpw_str(&w, "type");   tv[0] = bpw_str(&w, "requestSiri");
    tk[1] = bpw_str(&w, "params"); tv[1] = params;
    int top = bpw_dict(&w, tk, tv, 2);
    int rc = (bpw_finish(&w, top) == 0) ? send_bplist_command(ap, w.body.p, w.body.n) : -1;
    bpw_free(&w);
    return rc;
}

/* Button down (2) then up (3). With the down alone Siri thinks the button is still held and never closes. */
int wc_airplay_send_siri(wc_airplay_t *ap)
{
    int rc = send_siri_action(ap, 2);
    return rc == 0 ? send_siri_action(ap, 3) : rc;
}

int wc_airplay_send_night_mode(wc_airplay_t *ap, int is_night)
{
    ap->night_mode = is_night ? 1 : 0;
    bpw_t w;
    bpw_init(&w);
    int pk = bpw_str(&w, "nightMode"), pv = bpw_bool(&w, ap->night_mode);
    int params = bpw_dict(&w, &pk, &pv, 1);
    int tk[2], tv[2];
    tk[0] = bpw_str(&w, "type");   tv[0] = bpw_str(&w, "setNightMode");
    tk[1] = bpw_str(&w, "params"); tv[1] = params;
    int top = bpw_dict(&w, tk, tv, 2);
    int rc = (bpw_finish(&w, top) == 0) ? send_bplist_command(ap, w.body.p, w.body.n) : -1;
    bpw_free(&w);
    return rc;
}

int wc_airplay_send_force_keyframe(wc_airplay_t *ap)
{
    if (!ap || !ap->video_configured) return -1;
    bpw_t w;
    bpw_init(&w);
    int tk = bpw_str(&w, "type"), tv = bpw_str(&w, "forceKeyFrame");
    int top = bpw_dict(&w, &tk, &tv, 1);
    int rc = (bpw_finish(&w, top) == 0) ? send_bplist_command(ap, w.body.p, w.body.n) : -1;
    bpw_free(&w);
    return rc;
}

int wc_airplay_send_request_ui(wc_airplay_t *ap)
{
    if (!ap) return -1;
    bpw_t w;
    bpw_init(&w);
    int tk = bpw_str(&w, "type"), tv = bpw_str(&w, "requestUI");
    int top = bpw_dict(&w, &tk, &tv, 1);
    int rc = (bpw_finish(&w, top) == 0) ? send_bplist_command(ap, w.body.p, w.body.n) : -1;
    bpw_free(&w);
    wc_log("AirPlay -> sending POST /command requestUI on :7001 (rc=%d)", rc);
    return rc;
}

/* ---------- Comprehensive Offline Self-Test (HAP + Encrypted RTSP + DataStream + Legacy MFi-SAP) ---------- */
typedef struct {
    wc_buf_t tx_stream;
    uint8_t last_tx[8192];
    size_t last_tx_len;
    int tx_cnt;
    wc_buf_t evt_stream;
    int evt_tx_cnt;
    int vid_cnt;
    int last_idr;
    uint8_t last_vid[512];
    size_t last_vid_len;
    int aud_cnt;
    uint8_t last_aud[128];
    size_t last_aud_len;
    uint8_t last_udp[1400];
    size_t last_udp_len;
    int udp_tx_cnt;
    int mic_on_cnt;
    int mic_off_cnt;
} ap_mock_t;

static int mock_ap_tx(void *ctx, const uint8_t *d, size_t l)
{
    ap_mock_t *m = (ap_mock_t *)ctx;
    if (l <= sizeof m->last_tx) { memcpy(m->last_tx, d, l); m->last_tx_len = l; }
    wc_buf_put(&m->tx_stream, d, l);
    m->tx_cnt++;
    return 0;
}
static int mock_ap_evt_tx(void *ctx, const uint8_t *d, size_t l)
{
    ap_mock_t *m = (ap_mock_t *)ctx;
    wc_buf_put(&m->evt_stream, d, l);
    m->evt_tx_cnt++;
    return 0;
}
static void mock_ap_vid(void *ctx, const uint8_t *d, size_t l, int is_idr)
{
    ap_mock_t *m = (ap_mock_t *)ctx;
    m->vid_cnt++; m->last_idr = is_idr;
    if (l <= sizeof m->last_vid) { memcpy(m->last_vid, d, l); m->last_vid_len = l; }
}
static void mock_ap_aud(void *ctx, const uint8_t *d, size_t l)
{
    ap_mock_t *m = (ap_mock_t *)ctx;
    m->aud_cnt++;
    if (l <= sizeof m->last_aud) { memcpy(m->last_aud, d, l); m->last_aud_len = l; }
}
static int mock_ap_udp(void *ctx, uint16_t sp, uint16_t dp, const uint8_t *d, size_t l)
{
    (void)sp; (void)dp;
    ap_mock_t *m = (ap_mock_t *)ctx;
    if (l <= sizeof m->last_udp) { memcpy(m->last_udp, d, l); m->last_udp_len = l; }
    m->udp_tx_cnt++;
    return 0;
}
static void mock_mic_ctl(void *ctx, int en, int sr)
{
    (void)sr;
    ap_mock_t *m = (ap_mock_t *)ctx;
    if (en) m->mic_on_cnt++; else m->mic_off_cnt++;
}

/* Strip HTTP/RTSP response headers from a single plaintext reply and return body pointer */
static const uint8_t *strip_rtsp_hdr(const uint8_t *buf, size_t len, size_t *blen_out)
{
    for (size_t i = 0; i + 3 < len; i++) {
        if (buf[i] == '\r' && buf[i + 1] == '\n' && buf[i + 2] == '\r' && buf[i + 3] == '\n') {
            *blen_out = len - (i + 4);
            return buf + i + 4;
        }
    }
    *blen_out = 0;
    return NULL;
}

int wc_airplay_selftest(void)
{
    /* 0. Run complete HAP cryptographic selftest (RFC 8032 + leading-zero SRP + M1..M6 + Pair-Verify + Framing) */
    int hrc = wc_hap_selftest();
    if (hrc != 0) return hrc;

    wc_mfi_t mfi;
    wc_mfi_init(&mfi);
    mbedtls_pk_init(&mfi.pk);
    mfi.pk_inited = 1;
    if (mbedtls_pk_setup(&mfi.pk, mbedtls_pk_info_from_type(MBEDTLS_PK_RSA)) != 0 ||
        mbedtls_rsa_gen_key(mbedtls_pk_rsa(mfi.pk), mbedtls_ctr_drbg_random, &mfi.drbg, 1024, 65537) != 0) {
        wc_mfi_free(&mfi); return -10;
    }
    mfi.cert_der = malloc(16);
    if (!mfi.cert_der) { wc_mfi_free(&mfi); return -11; }
    memset(mfi.cert_der, 0x30, 16);
    mfi.cert_len = 16;
    mfi.sw_ready = 1;

    ap_mock_t mk;
    memset(&mk, 0, sizeof mk);
    wc_airplay_t ap;
    wc_airplay_init(&ap, 1280, 720, 20, 180, &mfi, mock_ap_tx, &mk, mock_ap_vid, &mk, mock_ap_aud, &mk);
    ap.event_tx_fn = mock_ap_evt_tx; ap.event_tx_ctx = &mk;
    ap.udp_tx_fn = mock_ap_udp; ap.udp_tx_ctx = &mk;
    ap.mic_ctl_fn = mock_mic_ctl; ap.mic_ctl_ctx = &mk;
    wc_airplay_on_rtsp_open(&ap);
    wc_airplay_on_event_open(&ap);

    /* 1. Verify GET /info outputs valid bplist00 with features, pk(32B), pi, & modes{resources,appStates}! */
    const char *r_info = "GET /info RTSP/1.0\r\nCSeq: 1\r\n\r\n";
    if (wc_airplay_on_rtsp_data(&ap, (const uint8_t *)r_info, strlen(r_info)) != 0) {
        wc_airplay_free(&ap); wc_mfi_free(&mfi); return -110;
    }
    size_t iblen = 0;
    const uint8_t *ibody = strip_rtsp_hdr(mk.last_tx, mk.last_tx_len, &iblen);
    bp_t ibp;
    uint64_t fv = 0, feat_out = 0, pkv = 0, mdv = 0, resv = 0;
    const uint8_t *pk_ptr = NULL; size_t pk_sz = 0;
    if (!ibody || bp_init(&ibp, ibody, iblen) != 0 ||
        bp_dict_find(&ibp, ibp.top_obj, "features", &fv) != 0 ||
        bp_get_uint(&ibp, fv, &feat_out) != 0 || feat_out != WC_CARPLAY_FEATURES_U64 ||
        bp_dict_find(&ibp, ibp.top_obj, "pk", &pkv) != 0 ||
        bp_get_data(&ibp, pkv, &pk_ptr, &pk_sz) != 0 || pk_sz != 32 ||
        memcmp(pk_ptr, ap.hap.acc_ltpk, 32) != 0 ||
        bp_dict_find(&ibp, ibp.top_obj, "modes", &mdv) != 0 ||
        bp_dict_find(&ibp, mdv, "resources", &resv) != 0) {
        wc_airplay_free(&ap); wc_mfi_free(&mfi); return -111;
    }
    /* Verify AIS R22 audioFormats subset invariant AND audioLatencies audioType schema */
    {
        uint64_t afv = 0, afcnt = 0; size_t afpos = 0;
        if (bp_dict_find(&ibp, ibp.top_obj, "audioFormats", &afv) != 0 ||
            bp_array_info(&ibp, afv, &afpos, &afcnt) != 0 || afcnt < 6) {
            wc_airplay_free(&ap); wc_mfi_free(&mfi); return -113;
        }
        for (uint64_t i = 0; i < afcnt; i++) {
            uint64_t d = bp_rd_be(ibp.buf + afpos + (size_t)i * ibp.ref_sz, ibp.ref_sz);
            uint64_t iv = 0, ov = 0, inf = 0, outf = 0;
            uint64_t ftv = 0; char fts[32] = "";
            if (bp_dict_find(&ibp, d, "audioType", &ftv) != 0 || bp_get_str(&ibp, ftv, fts, sizeof fts) != 0 || !fts[0]) {
                wc_airplay_free(&ap); wc_mfi_free(&mfi); return -138;
            }
            if (bp_dict_find(&ibp, d, "audioInputFormats", &iv) == 0 && bp_get_uint(&ibp, iv, &inf) == 0) {
                if (bp_dict_find(&ibp, d, "audioOutputFormats", &ov) != 0 ||
                    bp_get_uint(&ibp, ov, &outf) != 0 || (inf & ~outf) != 0) {
                    wc_airplay_free(&ap); wc_mfi_free(&mfi); return -114;
                }
            }
        }
        uint64_t alv = 0, alcnt = 0; size_t alpos = 0;
        if (bp_dict_find(&ibp, ibp.top_obj, "audioLatencies", &alv) != 0 ||
            bp_array_info(&ibp, alv, &alpos, &alcnt) != 0 || alcnt < 4) {
            wc_airplay_free(&ap); wc_mfi_free(&mfi); return -134;
        }
        for (uint64_t i = 0; i < alcnt; i++) {
            uint64_t d = bp_rd_be(ibp.buf + alpos + (size_t)i * ibp.ref_sz, ibp.ref_sz);
            uint64_t olv = 0, ol = 99;
            if (bp_dict_find(&ibp, d, "outputLatencyMicros", &olv) != 0 || bp_get_uint(&ibp, olv, &ol) != 0 || ol != 0) {
                wc_airplay_free(&ap); wc_mfi_free(&mfi); return -135;
            }
        }
        /* Four HID devices, and the touch descriptor carries this screen's size */
        uint64_t hv = 0, hcnt = 0, hdv = 0; size_t hpos = 0;
        const uint8_t *hd = NULL; size_t hdl = 0;
        if (bp_dict_find(&ibp, ibp.top_obj, "hidDevices", &hv) != 0 ||
            bp_array_info(&ibp, hv, &hpos, &hcnt) != 0 || hcnt != 4 ||
            bp_dict_find(&ibp, bp_rd_be(ibp.buf + hpos, ibp.ref_sz), "hidDescriptor", &hdv) != 0 ||
            bp_get_data(&ibp, hdv, &hd, &hdl) != 0 || hdl != HID_TOUCH_DESC_LEN ||
            memmem(hd, hdl, "\x26\x00\x05\x09\x30", 5) == NULL || memmem(hd, hdl, "\x26\xD0\x02\x09\x31", 5) == NULL) {
            wc_airplay_free(&ap); wc_mfi_free(&mfi); return -139;
        }
        /* bt_audio_only=1 (Split): R1.4.14 type=100 + spec-compliant AltAudio type=101 (3 entries) + MainAudio Never(1000) */
        ap.bt_audio_only = 1;
        if (wc_airplay_on_rtsp_data(&ap, (const uint8_t *)r_info, strlen(r_info)) != 0) {
            wc_airplay_free(&ap); wc_mfi_free(&mfi); return -136;
        }
        size_t bbl = 0;
        const uint8_t *bb = strip_rtsp_hdr(mk.last_tx, mk.last_tx_len, &bbl);
        bp_t bbp;
        uint64_t baf = 0, bal = 0, bafc = 99, balc = 99, bim = 0, bres = 0, brc = 0; size_t bpos = 0;
        if (!bb || bp_init(&bbp, bb, bbl) != 0 ||
            bp_dict_find(&bbp, bbp.top_obj, "audioFormats", &baf) != 0 ||
            bp_array_info(&bbp, baf, &bpos, &bafc) != 0 || bafc != 7 ||
            bp_dict_find(&bbp, bbp.top_obj, "audioLatencies", &bal) != 0 ||
            bp_array_info(&bbp, bal, &bpos, &balc) != 0 || balc != 6 ||
            bp_dict_find(&bbp, bbp.top_obj, "initialModes", &bim) != 0 ||
            bp_dict_find(&bbp, bim, "resources", &bres) != 0 ||
            bp_array_info(&bbp, bres, &bpos, &brc) != 0 || brc != 2) {
            wc_airplay_free(&ap); wc_mfi_free(&mfi); return -137;
        }
        {
            uint64_t r2 = bp_rd_be(bbp.buf + bpos + bbp.ref_sz, bbp.ref_sz);
            uint64_t tcv = 0, tc_out = 0, bcv = 0, bc_out = 0;
            if (bp_dict_find(&bbp, r2, "takeConstraint", &tcv) != 0 || bp_get_uint(&bbp, tcv, &tc_out) != 0 || tc_out != 1000 ||
                bp_dict_find(&bbp, r2, "borrowConstraint", &bcv) != 0 || bp_get_uint(&bbp, bcv, &bc_out) != 0 || bc_out != 1000) {
                wc_airplay_free(&ap); wc_mfi_free(&mfi); return -157;
            }
        }
        /* bt_audio_only=2 (All-BT fallback): the 6 formats and 4 latencies of R1.4.14 */
        ap.bt_audio_only = 2;
        if (wc_airplay_on_rtsp_data(&ap, (const uint8_t *)r_info, strlen(r_info)) != 0) {
            wc_airplay_free(&ap); wc_mfi_free(&mfi); return -158;
        }
        ap.bt_audio_only = 0;
        bb = strip_rtsp_hdr(mk.last_tx, mk.last_tx_len, &bbl);
        if (!bb || bp_init(&bbp, bb, bbl) != 0 ||
            bp_dict_find(&bbp, bbp.top_obj, "audioFormats", &baf) != 0 ||
            bp_array_info(&bbp, baf, &bpos, &bafc) != 0 || bafc != 6 || bp_dict_find(&bbp, bp_rd_be(bbp.buf + bpos, bbp.ref_sz), "audioType", &bal) == 0 ||
            bp_dict_find(&bbp, bbp.top_obj, "audioLatencies", &bal) != 0 ||
            bp_array_info(&bbp, bal, &bpos, &balc) != 0 || balc != 4) {
            wc_airplay_free(&ap); wc_mfi_free(&mfi); return -159;
        }
    }

    /* 2. Verify /fp-setup honestly returns 501 Not Implemented (Opus P0 #6) */
    const char *r_fp = "POST /fp-setup RTSP/1.0\r\nCSeq: 2\r\nContent-Length: 4\r\n\r\nFPLY";
    if (wc_airplay_on_rtsp_data(&ap, (const uint8_t *)r_fp, strlen(r_fp)) != 0 ||
        memmem(mk.last_tx, mk.last_tx_len, "501 Not Implemented", 19) == NULL) {
        wc_airplay_free(&ap); wc_mfi_free(&mfi); return -112;
    }

    /* 3. End-to-End Encrypted HAP RTSP Session -> SETUP (no et!) -> DataStream Video + Audio + Mic + Event (:7001)! */
    uint8_t sim_secret[32];
    for (int i = 0; i < 32; i++) sim_secret[i] = (uint8_t)(0xA5 ^ i);
    wc_hap_arm_session(&ap.hap, sim_secret, 32, "selftest-e2e");

    wc_hap_chan_t cli_ctrl, cli_evt;
    memset(&cli_ctrl, 0, sizeof cli_ctrl);
    memset(&cli_evt, 0, sizeof cli_evt);
    const mbedtls_md_info_t *md512 = mbedtls_md_info_from_type(MBEDTLS_MD_SHA512);
    mbedtls_hkdf(md512, (const uint8_t *)"Control-Salt", 12, sim_secret, 32,
                 (const uint8_t *)"Control-Write-Encryption-Key", 28, cli_ctrl.tx_key, 32);
    mbedtls_hkdf(md512, (const uint8_t *)"Control-Salt", 12, sim_secret, 32,
                 (const uint8_t *)"Control-Read-Encryption-Key", 27, cli_ctrl.rx_key, 32);
    cli_ctrl.active = 1;
    mbedtls_hkdf(md512, (const uint8_t *)"Events-Salt", 11, sim_secret, 32,
                 (const uint8_t *)"Events-Write-Encryption-Key", 27, cli_evt.rx_key, 32);
    cli_evt.active = 1;

    /* Verify RECORD before SETUP 110: forceKeyFrame blocked, requestUI allowed, POST /command returns {} bplist! */
    {
        const char *pre_rec = "RECORD rtsp://carplay/1 RTSP/1.0\r\nCSeq: 8\r\n\r\n";
        wc_buf_t pe = { NULL, 0, 0 }, prx = { NULL, 0, 0 };
        mk.tx_stream.n = 0;
        wc_hap_chan_encrypt_pack(&cli_ctrl, (const uint8_t *)pre_rec, strlen(pre_rec), &pe);
        if (wc_airplay_on_rtsp_data(&ap, pe.p, pe.n) != 0) return -115;
        wc_buf_free(&pe);
        if (!ap.ctrl_recording || ap.video_configured) return -116;
        if (wc_airplay_send_force_keyframe(&ap) == 0) return -117;
        mk.evt_stream.n = 0;
        if (wc_airplay_send_request_ui(&ap) != 0) return -118;
        wc_buf_t dec_ui = { NULL, 0, 0 };
        if (wc_hap_chan_decrypt_feed(&cli_evt, "cli_evt_ui", mk.evt_stream.p, mk.evt_stream.n, &dec_ui) != 0 ||
            memmem(dec_ui.p, dec_ui.n, "requestUI", 9) == NULL) {
            wc_buf_free(&dec_ui); return -118;
        }
        wc_buf_free(&dec_ui);
        mk.evt_stream.n = 0;
        if (wc_hap_chan_decrypt_feed(&cli_ctrl, "cli_pre", mk.tx_stream.p, mk.tx_stream.n, &prx) != 0) return -119;
        wc_buf_free(&prx);

        /* Send encrypted POST /command modesChanged -> verify valid empty bplist00 {} reply + entity parsed */
        bpw_t mc; bpw_init(&mc);
        int rk[2], rv2[2];
        rk[0] = bpw_str(&mc, "resourceID"); rv2[0] = bpw_uint(&mc, 1);
        rk[1] = bpw_str(&mc, "entity");     rv2[1] = bpw_uint(&mc, 1);
        int rdict = bpw_dict(&mc, rk, rv2, 2);
        int rarr  = bpw_array(&mc, &rdict, 1);
        int pk_r  = bpw_str(&mc, "resources");
        int pdict = bpw_dict(&mc, &pk_r, &rarr, 1);
        int ck[2], cv[2];
        ck[0] = bpw_str(&mc, "type");   cv[0] = bpw_str(&mc, "modesChanged");
        ck[1] = bpw_str(&mc, "params"); cv[1] = pdict;
        int ctop = bpw_dict(&mc, ck, cv, 2);
        bpw_finish(&mc, ctop);
        char mch[256];
        int mchl = snprintf(mch, sizeof mch,
            "POST /command RTSP/1.0\r\nCSeq: 9\r\nContent-Type: application/x-apple-binary-plist\r\nContent-Length: %u\r\n\r\n",
            (unsigned)mc.body.n);
        wc_buf_t mp = { NULL, 0, 0 }, me = { NULL, 0, 0 }, mr = { NULL, 0, 0 };
        wc_buf_put(&mp, mch, (size_t)mchl);
        wc_buf_put(&mp, mc.body.p, mc.body.n);
        bpw_free(&mc);
        mk.tx_stream.n = 0;
        wc_hap_chan_encrypt_pack(&cli_ctrl, mp.p, mp.n, &me);
        if (wc_airplay_on_rtsp_data(&ap, me.p, me.n) != 0) return -131;
        if (wc_hap_chan_decrypt_feed(&cli_ctrl, "cli_cmd", mk.tx_stream.p, mk.tx_stream.n, &mr) != 0) return -132;
        size_t cmbl = 0;
        const uint8_t *cmb = strip_rtsp_hdr(mr.p, mr.n, &cmbl);
        bp_t cmbp;
        if (!cmb || bp_init(&cmbp, cmb, cmbl) != 0 || ap.screen_owner_entity != 1) return -133;
        wc_buf_free(&mp); wc_buf_free(&me); wc_buf_free(&mr);
    }

    /* Send encrypted Phase-2 SETUP WITHOUT 'et' or 'shk' -> must arm HAP DataStream ChaCha20 (never plaintext!) */
    bpw_t s2w; bpw_init(&s2w);
    int vk[2], vv[2];
    vk[0] = bpw_str(&s2w, "type");               vv[0] = bpw_uint(&s2w, 110);
    vk[1] = bpw_str(&s2w, "streamConnectionID"); vv[1] = bpw_uint(&s2w, 77777);
    int vd = bpw_dict(&s2w, vk, vv, 2);
    int ak[6], av[6];
    ak[0] = bpw_str(&s2w, "type");               av[0] = bpw_uint(&s2w, 100);
    ak[1] = bpw_str(&s2w, "streamConnectionID"); av[1] = bpw_uint(&s2w, 88888);
    ak[2] = bpw_str(&s2w, "audioType");          av[2] = bpw_str(&s2w, "speechRecognition");
    ak[3] = bpw_str(&s2w, "ct");                 av[3] = bpw_uint(&s2w, 1);
    ak[4] = bpw_str(&s2w, "audioFormat");        av[4] = bpw_uint(&s2w, 0x40);
    ak[5] = bpw_str(&s2w, "dataPort");           av[5] = bpw_uint(&s2w, 55000);
    int ad = bpw_dict(&s2w, ak, av, 6);
    int sarr[2] = { vd, ad };
    int sa = bpw_array(&s2w, sarr, 2);
    int sk_t = bpw_str(&s2w, "streams");
    int s2top = bpw_dict(&s2w, &sk_t, &sa, 1);
    bpw_finish(&s2w, s2top);

    wc_buf_t plain_req = { NULL, 0, 0 }, enc_req = { NULL, 0, 0 }, dec_resp = { NULL, 0, 0 };
    char s2h[256];
    int s2hl = snprintf(s2h, sizeof s2h,
        "SETUP rtsp://carplay/1 RTSP/1.0\r\nCSeq: 10\r\nContent-Length: %u\r\n\r\n", (unsigned)s2w.body.n);
    wc_buf_put(&plain_req, s2h, (size_t)s2hl);
    wc_buf_put(&plain_req, s2w.body.p, s2w.body.n);
    const char *rec_s = "RECORD rtsp://carplay/1 RTSP/1.0\r\nCSeq: 11\r\n\r\n";
    wc_buf_put(&plain_req, rec_s, strlen(rec_s));
    bpw_free(&s2w);

    mk.tx_stream.n = 0;
    wc_hap_chan_encrypt_pack(&cli_ctrl, plain_req.p, plain_req.n, &enc_req);
    /* Feed coalesced encrypted SETUP+RECORD in 19-byte chunks */
    for (size_t o = 0; o < enc_req.n; o += 19) {
        size_t ch = (enc_req.n - o > 19) ? 19 : (enc_req.n - o);
        if (wc_airplay_on_rtsp_data(&ap, enc_req.p + o, ch) != 0) return -120;
    }
    if (!ap.streaming || !ap.video_configured || ap.aud_sr != 24000 || ap.aud_ch != 1 ||
        ap.vid_cipher != WC_CIPHER_CHACHA20 ||
        ap.mic_cipher != WC_CIPHER_CHACHA20 || !ap.mic_active ||
        memcmp(ap.aud_chacha_key, ap.mic_chacha_key, 32) == 0) {
        return -121;
    }
    if (wc_hap_chan_decrypt_feed(&cli_ctrl, "cli_rx", mk.tx_stream.p, mk.tx_stream.n, &dec_resp) != 0 ||
        memmem(dec_resp.p, dec_resp.n, "RTSP/1.0 200 OK", 15) == NULL) {
        return -122;
    }
    wc_buf_free(&plain_req); wc_buf_free(&enc_req); wc_buf_free(&dec_resp);

    /* Test HAP DataStream-Output ChaCha20 Video frame decryption */
    uint8_t avcc_pkt[128 + 20]; memset(avcc_pkt, 0, sizeof avcc_pkt);
    uint8_t avcc[19] = { 1,0x42,0,0x1e,0xff,0xe1, 0,4, 0x67,0x42,0x00,0x1e, 1, 0,4, 0x68,0xce,0x3c,0x80 };
    wr_le32(avcc_pkt + 0, 19); avcc_pkt[4] = 1;
    memcpy(avcc_pkt + 128, avcc, 19);
    if (wc_airplay_on_video_data(&ap, avcc_pkt, 128 + 19) != 0 || ap.sps_pps.n != 16) return -123;

    uint8_t ds_vid_key[32], ds_aud_dl[32], ds_mic_ul[32];
    wc_hap_derive_datastream_keys(&ap.hap, 77777, ds_vid_key, NULL);
    wc_hap_derive_datastream_keys(&ap.hap, 88888, ds_aud_dl, ds_mic_ul);

    uint8_t plain_idr[8] = { 0,0,0,4, 0x65,0x88,0x84,0x21 };
    uint8_t idr_pkt[128 + 8 + 16]; memset(idr_pkt, 0, sizeof idr_pkt);
    wr_le32(idr_pkt + 0, 8 + 16); idr_pkt[4] = 0x00; idr_pkt[5] = 0x10;
    uint8_t vnonce[12] = { 0 };
    mbedtls_chachapoly_context cc;
    mbedtls_chachapoly_init(&cc);
    mbedtls_chachapoly_setkey(&cc, ds_vid_key);
    mbedtls_chachapoly_encrypt_and_tag(&cc, 8, vnonce, idr_pkt, 128, plain_idr, idr_pkt + 128, idr_pkt + 128 + 8);
    mbedtls_chachapoly_free(&cc);
    if (wc_airplay_on_video_data(&ap, idr_pkt, sizeof idr_pkt) != 0 || mk.vid_cnt != 1 || !mk.last_idr)
        return -124;

    /* Test HAP DataStream-Input Mic RTP uplink decrypts cleanly on iPhone side with ds_mic_ul! */
    /* 20 ms at 16 kHz of a constant 0x1234 -> one 20 ms packet at the negotiated 24 kHz, big-endian, payload type 100 */
    uint8_t mic_pcm[640];
    for (int i = 0; i < 320; i++) { mic_pcm[2 * i] = 0x34; mic_pcm[2 * i + 1] = 0x12; }
    if (wc_airplay_send_mic_pcm(&ap, mic_pcm, sizeof mic_pcm) != 0 || mk.last_udp_len != 12 + 960 + 24 || mk.udp_tx_cnt != 1)
        return -125;
    if (mk.last_udp[1] != 100 || memcmp(mk.last_udp + 2, "\0\0\0\0\0\0\0\0\0\0", 10) != 0) return -140;
    if (wc_airplay_send_mic_pcm(&ap, mic_pcm, sizeof mic_pcm) != 0 || mk.udp_tx_cnt != 2 ||
        memcmp(mk.last_udp + 2, "\0\1\0\0\1\xE0\0\0\0\0", 10) != 0) return -141;
    uint8_t mnonce[12] = { 0 }, dec_mic[960];
    memcpy(mnonce + 4, mk.last_udp + 12 + 960 + 16, 8);
    mbedtls_chachapoly_init(&cc);
    mbedtls_chachapoly_setkey(&cc, ds_mic_ul);
    int mrc = mbedtls_chachapoly_auth_decrypt(&cc, 960, mnonce, mk.last_udp + 4, 8,
                                              mk.last_udp + 12 + 960, mk.last_udp + 12, dec_mic);
    mbedtls_chachapoly_free(&cc);
    if (mrc != 0) return -126;
    for (int i = 0; i < 480; i++)
        if (dec_mic[2 * i] != 0x12 || dec_mic[2 * i + 1] != 0x34) return -126;

    /* Downlink: big-endian packet arrives little-endian; /feedback then reports the stream's position */
    {
        uint8_t apk[12 + 4 + 24]; memset(apk, 0, sizeof apk);
        const uint8_t be_pcm[4] = { 0x12, 0x34, 0xAB, 0xCD };
        apk[0] = 0x80; apk[1] = 100; apk[6] = 0x10;    /* RTP time 0x1000 */
        uint8_t an[12] = { 0 };
        mbedtls_chachapoly_init(&cc);
        mbedtls_chachapoly_setkey(&cc, ds_aud_dl);
        mbedtls_chachapoly_encrypt_and_tag(&cc, 4, an, apk + 4, 8, be_pcm, apk + 12, apk + 16);
        mbedtls_chachapoly_free(&cc);
        wc_airplay_on_audio_udp(&ap, 50000, apk, sizeof apk);
        if (mk.aud_cnt != 1 || mk.last_aud_len != 4 || memcmp(mk.last_aud, "\x34\x12\xCD\xAB", 4) != 0) return -142;
        const uint8_t mono[2] = { 0x12, 0x34 };
        deliver_lpcm(&ap, mono, 2, 44100, 1);
        if (mk.last_aud_len != 4 || memcmp(mk.last_aud, "\x34\x12\x34\x12", 4) != 0 || ap.aud_ch != 2) return -143;

        /* Split-BT (1) must suppress type=100 MainAudio (zero BT echo) and deliver type=101 AltAudio! */
        ap.bt_audio_only = 1;
        int aud_before = mk.aud_cnt;
        wc_airplay_on_audio_udp(&ap, 50000, apk, sizeof apk);
        if (mk.aud_cnt != aud_before || ap.bt_sup_cnt != 1) return -160;
        ap.aud_slots[0].type = 101;
        wc_airplay_on_audio_udp(&ap, 50000, apk, sizeof apk);
        if (mk.aud_cnt != aud_before + 1) return -161;
        /* All-BT (2) must suppress even type=101! */
        ap.bt_audio_only = 2;
        wc_airplay_on_audio_udp(&ap, 50000, apk, sizeof apk);
        if (mk.aud_cnt != aud_before + 1) return -162;
        ap.aud_slots[0].type = 100;
        ap.bt_audio_only = 0;

        const char *fbq = "POST /feedback RTSP/1.0\r\nCSeq: 12\r\n\r\n";
        wc_buf_t fe = { NULL, 0, 0 }, fr = { NULL, 0, 0 };
        mk.tx_stream.n = 0;
        wc_hap_chan_encrypt_pack(&cli_ctrl, (const uint8_t *)fbq, strlen(fbq), &fe);
        if (wc_airplay_on_rtsp_data(&ap, fe.p, fe.n) != 0 ||
            wc_hap_chan_decrypt_feed(&cli_ctrl, "cli_fb", mk.tx_stream.p, mk.tx_stream.n, &fr) != 0) return -144;
        size_t fbl = 0, fpos = 0;
        const uint8_t *fb = strip_rtsp_hdr(fr.p, fr.n, &fbl);
        bp_t fbp; uint64_t fsv = 0, fcnt = 0, fx = 0, fst = 0;
        if (!fb || bp_init(&fbp, fb, fbl) != 0 || bp_dict_find(&fbp, fbp.top_obj, "streams", &fsv) != 0 ||
            bp_array_info(&fbp, fsv, &fpos, &fcnt) != 0 || fcnt != 1 ||
            bp_dict_find(&fbp, bp_rd_be(fbp.buf + fpos, fbp.ref_sz), "sampleTime", &fx) != 0 ||
            bp_get_uint(&fbp, fx, &fst) != 0 || fst < 0x1000 || fst > 0x1000 + 24000) return -145;
        wc_buf_free(&fe); wc_buf_free(&fr);
    }

    /* Clock: a phone 100 s ahead is followed, an answer to another request is ignored */
    {
        ap.peer_timing_port = 50001;
        wc_airplay_send_timing_req(&ap);
        uint64_t t1 = rd_be64(mk.last_udp + 24), ahead = (uint64_t)100 << 32;
        uint8_t tr[32]; memset(tr, 0, sizeof tr);
        tr[0] = 0x80; tr[1] = 0xD3;
        wr_be64(tr + 8, t1 + 1); wr_be64(tr + 16, t1 + ahead); wr_be64(tr + 24, t1 + ahead);
        wc_airplay_on_timing_udp(&ap, 50001, tr, sizeof tr);
        if (ap.ntp_synced) return -146;
        wr_be64(tr + 8, t1);
        wc_airplay_on_timing_udp(&ap, 50001, tr, sizeof tr);
        if (!ap.ntp_synced || (ap.ntp_offset >> 32) < 98 || (ap.ntp_offset >> 32) > 101) return -147;
    }

    /* Test Encrypted Event Channel (:7001) outbound commands decrypt cleanly with Events-Write-Encryption-Key! */
    mk.evt_stream.n = 0;
    if (wc_airplay_send_touch(&ap, 0, 0.5f, 0.5f) != 0 ||
        wc_airplay_send_touch(&ap, 1, 0.5f, 0.5f) != 0 ||
        wc_airplay_send_knob(&ap, 101) != 0 ||
        wc_airplay_send_siri(&ap) != 0 ||
        wc_airplay_send_force_keyframe(&ap) != 0) return -127;
    wc_buf_t dec_evt = { NULL, 0, 0 };
    if (wc_hap_chan_decrypt_feed(&cli_evt, "cli_evt", mk.evt_stream.p, mk.evt_stream.n, &dec_evt) != 0 ||
        memmem(dec_evt.p, dec_evt.n, "POST /command RTSP/1.0", 22) == NULL) {
        wc_buf_free(&dec_evt); return -128;
    }
    /* touch down/up, knob turn + release, Siri 2 + 3, key frame: 7 commands, each plist as the iPhone wants it */
    {
        size_t o = 0;
        int ncmd = 0;
        while (o < dec_evt.n) {
            size_t rest = 0;
            const uint8_t *cb = strip_rtsp_hdr(dec_evt.p + o, dec_evt.n - o, &rest);
            const char *cl = cb ? memmem(dec_evt.p + o, dec_evt.n - o, "Content-Length: ", 16) : NULL;
            size_t cbl = cl ? (size_t)atoi(cl + 16) : 0;
            bp_t cp; uint64_t tv2 = 0, x = 0, y = 0; char ct[32] = "", cu[32] = "";
            if (!cb || cbl == 0 || cbl > rest || bp_init(&cp, cb, cbl) != 0 ||
                bp_dict_find(&cp, cp.top_obj, "type", &tv2) != 0 || bp_get_str(&cp, tv2, ct, sizeof ct) != 0) return -148;
            if (ncmd < 4) {
                const uint8_t *hr = NULL; size_t hrl = 0;
                if (strcmp(ct, "hidSendReport") != 0 || bp_dict_find(&cp, cp.top_obj, "params", &x) == 0 ||
                    bp_dict_find(&cp, cp.top_obj, "uuid", &x) != 0 || bp_get_str(&cp, x, cu, sizeof cu) != 0 ||
                    bp_dict_find(&cp, cp.top_obj, "hidReport", &x) != 0 || bp_get_data(&cp, x, &hr, &hrl) != 0) return -149;
                static const uint8_t want_t[12] = { 0, 1, 0x80, 0x02, 0x68, 0x01, 1, 0, 0, 0, 0, 0 };
                if (ncmd == 0 && (strcmp(cu, "2a2a2a2a") != 0 || hrl != 12 || memcmp(hr, want_t, 12) != 0)) return -150;
                if (ncmd == 1 && (hrl != 12 || hr[1] != 0)) return -151;
                if (ncmd == 2 && (strcmp(cu, "2a2a2a2b") != 0 || hrl != 4 || hr[3] != 1)) return -152;
                if (ncmd == 3 && (hrl != 4 || hr[3] != 0)) return -153;
            } else if (ncmd < 6) {
                uint64_t act = 0;
                if (strcmp(ct, "requestSiri") != 0 || bp_dict_find(&cp, cp.top_obj, "params", &x) != 0 ||
                    bp_dict_find(&cp, x, "siriAction", &y) != 0 || bp_get_uint(&cp, y, &act) != 0 ||
                    act != (uint64_t)(ncmd - 2)) return -154;
            } else if (strcmp(ct, "forceKeyFrame") != 0) return -155;
            ncmd++;
            o = (size_t)(cb - dec_evt.p) + cbl;
        }
        if (ncmd != 7) return -156;
    }
    wc_buf_free(&dec_evt);

    /* Verify closed :7001 returns -1 (so forceKeyFrame retries) and NEVER leaks outbound events onto :7000! */
    size_t pre_ctrl_tx = mk.tx_stream.n;
    wc_airplay_on_event_close(&ap);
    if (wc_airplay_send_force_keyframe(&ap) == 0 || mk.tx_stream.n != pre_ctrl_tx) return -129;

    /* Verify :7000 close resets streaming, mic, & HAP session keys cleanly (Opus P1 #1 + Codex P1 #1) */
    wc_airplay_on_rtsp_close(&ap);
    if (ap.streaming || ap.mic_active || ap.hap.verified || ap.hap.ctrl_ch.active) return -130;

    wc_buf_free(&mk.tx_stream);
    wc_buf_free(&mk.evt_stream);
    wc_buf_free(&cli_ctrl.frame_rx);
    wc_buf_free(&cli_evt.frame_rx);
    wc_airplay_free(&ap);
    wc_mfi_free(&mfi);
    return 0;
}
