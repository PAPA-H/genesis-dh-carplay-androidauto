#ifndef WC_COMMON_H
#define WC_COMMON_H

#include <stddef.h>
#include <stdint.h>

#define APPLE_VID       0x05ac
#define APPLE_PID_MIN   0x1290
#define APPLE_PID_MAX   0x12af
#define MAX_USB_BULK    16384
#define MAX_PLIST_LEN   (256 * 1024)

extern volatile int g_running;

void wc_log(const char *fmt, ...);
void wc_set_status(const char *fmt, ...);
void wc_mask_serial(const char *s, char *out, size_t sz);
uint64_t wc_mono_ms(void);

static inline uint16_t rd_be16(const uint8_t *p) { return ((uint16_t)p[0] << 8) | p[1]; }
static inline uint32_t rd_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
static inline uint16_t rd_le16(const uint8_t *p) { return (uint16_t)p[0] | ((uint16_t)p[1] << 8); }
static inline uint32_t rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline void wr_be16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static inline void wr_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
static inline void wr_le16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static inline void wr_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

typedef struct { uint8_t *p; size_t n, cap; } wc_buf_t;
int wc_buf_put(wc_buf_t *b, const void *d, size_t n);
void wc_buf_drop(wc_buf_t *b, size_t n);
void wc_buf_free(wc_buf_t *b);

#endif
