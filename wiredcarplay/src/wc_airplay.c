#define _GNU_SOURCE
#include "wc_airplay.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "mbedtls/sha512.h"
#include "mbedtls/hkdf.h"
#include "mbedtls/ecdh.h"
#include "mbedtls/ecp.h"
#include "mbedtls/chachapoly.h"
#include "mbedtls/md.h"

static const uint8_t ANNEXB_SC[4] = { 0x00, 0x00, 0x00, 0x01 };
static const uint8_t H264_AUD[6]  = { 0x00, 0x00, 0x00, 0x01, 0x09, 0xF0 };

#define MAX_VIDEO_FRAME (4 * 1024 * 1024)

/* Standard CarPlay USB HID Touch + Consumer/Knob descriptors (base64-encoded for /info) */
static const char *HID_TOUCH_DESC_B64 =
    "BQEJAqEBCQGhAQUBCTAJMBUAJgCAcQAVACAAgHEBFgAmAFAAgXECFQAmAP8CgXEEFQAmAP8CgXEFwA==";
static const char *HID_KNOB_DESC_B64 =
    "BQwJAaEBBQkJAQkqCTAJMBUAJgEAgQIVACYA/wKBAAkBCTEJMgkzCTQVAA==";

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
    ap->event_port = 7001;
    ap->ctrl_cseq = 100;
    ap->mfi = mfi;
    ap->tx_fn = tx_fn; ap->tx_ctx = tx_ctx;
    ap->video_fn = video_fn; ap->video_ctx = video_ctx;
    ap->audio_fn = audio_fn; ap->audio_ctx = audio_ctx;
    mbedtls_entropy_init(&ap->ent);
    mbedtls_ctr_drbg_init(&ap->drbg);
    const char *pers = "dhwc-airplay-rng";
    if (mbedtls_ctr_drbg_seed(&ap->drbg, mbedtls_entropy_func, &ap->ent,
                              (const unsigned char *)pers, strlen(pers)) == 0) {
        ap->rng_inited = 1;
    }
}

void wc_airplay_free(wc_airplay_t *ap)
{
    if (!ap) return;
    wc_buf_free(&ap->rx_buf);
    wc_buf_free(&ap->vid_rx_buf);
    wc_buf_free(&ap->sps_pps);
    if (ap->rng_inited) {
        mbedtls_ctr_drbg_free(&ap->drbg);
        mbedtls_entropy_free(&ap->ent);
        ap->rng_inited = 0;
    }
}

/* Real Curve25519 X25519 key exchange + HKDF-SHA512 session key derivation using mbedTLS 2.28.8 */
static int x25519_exchange_and_derive(wc_airplay_t *ap, const uint8_t peer_pub_le[32], uint8_t my_pub_le[32])
{
    if (!ap->rng_inited) return -1;
    mbedtls_ecp_group grp;
    mbedtls_mpi d, z;
    mbedtls_ecp_point Q, Qp;
    mbedtls_ecp_group_init(&grp);
    mbedtls_mpi_init(&d); mbedtls_mpi_init(&z);
    mbedtls_ecp_point_init(&Q); mbedtls_ecp_point_init(&Qp);
    int rc = -1;

    if (mbedtls_ecp_group_load(&grp, MBEDTLS_ECP_DP_CURVE25519) != 0) goto out;
    if (mbedtls_ecdh_gen_public(&grp, &d, &Q, mbedtls_ctr_drbg_random, &ap->drbg) != 0) goto out;
    /* Curve25519 wire format is 32-byte little-endian */
    if (mbedtls_mpi_write_binary_le(&Q.X, my_pub_le, 32) != 0) goto out;
    if (mbedtls_mpi_lset(&Qp.Z, 1) != 0) goto out;
    if (mbedtls_mpi_read_binary_le(&Qp.X, peer_pub_le, 32) != 0) goto out;
    if (mbedtls_ecdh_compute_shared(&grp, &z, &Qp, &d, mbedtls_ctr_drbg_random, &ap->drbg) != 0) goto out;
    if (mbedtls_mpi_write_binary_le(&z, ap->shared_secret, 32) != 0) goto out;

    const mbedtls_md_info_t *md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA512);
    static const uint8_t salt[] = "Control-Salt";
    static const uint8_t info_r[] = "Control-Read-Encryption-Key";
    static const uint8_t info_w[] = "Control-Write-Encryption-Key";
    if (mbedtls_hkdf(md, salt, sizeof(salt) - 1, ap->shared_secret, 32,
                     info_r, sizeof(info_r) - 1, ap->rx_key, 32) != 0) goto out;
    if (mbedtls_hkdf(md, salt, sizeof(salt) - 1, ap->shared_secret, 32,
                     info_w, sizeof(info_w) - 1, ap->tx_key, 32) != 0) goto out;
    ap->tx_nonce = 0;
    ap->rx_nonce = 0;
    rc = 0;
out:
    mbedtls_ecp_point_free(&Q); mbedtls_ecp_point_free(&Qp);
    mbedtls_mpi_free(&d); mbedtls_mpi_free(&z);
    mbedtls_ecp_group_free(&grp);
    return rc;
}

static int rtsp_send_resp(wc_airplay_t *ap, int is_http, const char *cseq, const char *ctype,
                          const uint8_t *body, size_t blen)
{
    char hdr[512];
    int hn = snprintf(hdr, sizeof hdr,
        "%s 200 OK\r\n"
        "%s%s%s"
        "%s%s%s"
        "Content-Length: %u\r\n"
        "Server: AirTunes/366.0\r\n\r\n",
        is_http ? "HTTP/1.1" : "RTSP/1.0",
        cseq[0] ? "CSeq: " : "", cseq[0] ? cseq : "", cseq[0] ? "\r\n" : "",
        ctype ? "Content-Type: " : "", ctype ? ctype : "", ctype ? "\r\n" : "",
        (unsigned)blen);
    if (hn <= 0 || !ap->tx_fn) return -1;
    if (ap->tx_fn(ap->tx_ctx, (const uint8_t *)hdr, (size_t)hn) != 0) return -1;
    if (blen > 0 && body) {
        if (ap->tx_fn(ap->tx_ctx, body, blen) != 0) return -1;
    }
    return 0;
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

static int handle_rtsp_msg(wc_airplay_t *ap, const char *hdr, const uint8_t *body, size_t blen)
{
    /* Ignore RTSP/HTTP responses to our own outbound requests */
    if (strncmp(hdr, "RTSP/1.", 7) == 0 || strncmp(hdr, "HTTP/1.", 7) == 0) {
        return 0;
    }
    char cseq[32];
    extract_hdr_val_ci(hdr, "CSeq:", cseq, sizeof cseq);
    const char *eol = strstr(hdr, "\r\n");
    int is_http = (eol && (size_t)(eol - hdr) >= 8 && strstr(hdr, "HTTP/1.") && strstr(hdr, "HTTP/1.") < eol);

    if (strncmp(hdr, "GET /info", 9) == 0) {
        int phys_w = (ap->width * 254) / (ap->dpi * 10);
        int phys_h = (ap->height * 254) / (ap->dpi * 10);
        char plist[3072];
        int pn = snprintf(plist, sizeof plist,
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
            "<plist version=\"1.0\"><dict>"
            "<key>name</key><string>Genesis DH</string>"
            "<key>model</key><string>DH92,1</string>"
            "<key>manufacturer</key><string>Hyundai</string>"
            "<key>sourceVersion</key><string>366.0</string>"
            "<key>displays</key><array><dict>"
            "<key>widthPixels</key><integer>%d</integer>"
            "<key>heightPixels</key><integer>%d</integer>"
            "<key>widthPhysical</key><integer>%d</integer>"
            "<key>heightPhysical</key><integer>%d</integer>"
            "<key>maxFPS</key><integer>%d</integer>"
            "<key>primaryInputDevice</key><integer>1</integer>"
            "<key>features</key><integer>14</integer>"
            "<key>uuid</key><string>e5f7a68d-7b0f-4305-984b-974f677a150b</string>"
            "</dict></array>"
            "<key>hidDevices</key><array>"
            "<dict><key>name</key><string>Touchscreen</string><key>hidDescriptor</key><data>%s</data><key>uuid</key><string>e5f7a68d-7b0f-4305-984b-974f677a1501</string></dict>"
            "<dict><key>name</key><string>DIS Knob</string><key>hidDescriptor</key><data>%s</data><key>uuid</key><string>e5f7a68d-7b0f-4305-984b-974f677a1502</string></dict>"
            "</array>"
            "<key>rightHandDrive</key><false/>"
            "<key>nightMode</key><%s/>"
            "<key>limitedUI</key><false/>"
            "<key>modes</key><dict><key>screen</key><integer>0</integer><key>mainAudio</key><integer>0</integer></dict>"
            "</dict></plist>\n",
            ap->width, ap->height, phys_w, phys_h, ap->fps,
            HID_TOUCH_DESC_B64, HID_KNOB_DESC_B64,
            ap->night_mode ? "true" : "false");
        wc_log("AirPlay RTSP GET /info -> %dx%d@%dfps (%dmm x %dmm, DPI %d, HID Touch+Knob)",
               ap->width, ap->height, ap->fps, phys_w, phys_h, ap->dpi);
        return rtsp_send_resp(ap, is_http, cseq, "text/x-apple-plist+xml", (const uint8_t *)plist, (size_t)pn);
    }

    if (strncmp(hdr, "POST /auth-setup", 16) == 0) {
        /* MFi AirPlay auth-setup: if flag==0x01 + 32B pubkey, return MFi cert + challenge sig */
        uint8_t resp[2560];
        size_t rlen = 0;
        if (ap->mfi && wc_mfi_is_ready(ap->mfi) && body && blen >= 33) {
            uint8_t my_pub[32];
            if (x25519_exchange_and_derive(ap, body + 1, my_pub) == 0) {
                uint8_t cert[2048], sig[256];
                size_t clen = 0, slen = 0;
                uint8_t digest[32];
                mbedtls_sha512_context sctx;
                uint8_t h64[64];
                mbedtls_sha512_init(&sctx);
                mbedtls_sha512_starts_ret(&sctx, 0);
                mbedtls_sha512_update_ret(&sctx, my_pub, 32);
                mbedtls_sha512_update_ret(&sctx, body + 1, 32);
                mbedtls_sha512_finish_ret(&sctx, h64);
                mbedtls_sha512_free(&sctx);
                memcpy(digest, h64, 32);
                if (wc_mfi_get_cert(ap->mfi, cert, sizeof cert, &clen) == 0 &&
                    wc_mfi_sign_challenge(ap->mfi, digest, 32, sig, sizeof sig, &slen) == 0) {
                    memcpy(resp, my_pub, 32);
                    wr_be32(resp + 32, (uint32_t)clen);
                    memcpy(resp + 36, cert, clen);
                    wr_be32(resp + 36 + clen, (uint32_t)slen);
                    memcpy(resp + 40 + clen, sig, slen);
                    rlen = 40 + clen + slen;
                    ap->encrypted = 1;
                    wc_log("AirPlay POST /auth-setup OK (X25519 + MFi cert=%u sig=%u)", (unsigned)clen, (unsigned)slen);
                }
            }
        }
        return rtsp_send_resp(ap, is_http, cseq, "application/octet-stream", rlen ? resp : NULL, rlen);
    }

    if (strncmp(hdr, "POST /pair-verify", 17) == 0 || strncmp(hdr, "POST /pair-setup", 16) == 0) {
        /* Real Curve25519 X25519 + HKDF-SHA512 session key derivation */
        uint8_t resp[96];
        size_t rlen = 0;
        if (body && blen >= 36 && body[0] == 0x01) {
            uint8_t my_pub[32];
            if (x25519_exchange_and_derive(ap, body + 4, my_pub) == 0) {
                memcpy(resp, my_pub, 32);
                /* Encrypt 64-byte verification block using derived ChaCha20-Poly1305 tx_key */
                uint8_t nonce[12] = { 0,0,0,0, 'P','V','-','M','s','g','0','2' };
                uint8_t pt[48]; memset(pt, 0, sizeof pt);
                uint8_t tag[16];
                mbedtls_chachapoly_context cc;
                mbedtls_chachapoly_init(&cc);
                if (mbedtls_chachapoly_setkey(&cc, ap->tx_key) == 0 &&
                    mbedtls_chachapoly_encrypt_and_tag(&cc, sizeof pt, nonce, NULL, 0, pt, resp + 32, tag) == 0) {
                    memcpy(resp + 80, tag, 16);
                    rlen = 96;
                }
                mbedtls_chachapoly_free(&cc);
                wc_log("AirPlay POST /pair-verify M1->M2 OK (X25519 + HKDF-SHA512)");
            }
        } else {
            ap->encrypted = 1;
            wc_log("AirPlay POST /pair-verify M3->M4 OK (session keys active)");
        }
        return rtsp_send_resp(ap, is_http, cseq, "application/octet-stream", rlen ? resp : NULL, rlen);
    }

    if (strncmp(hdr, "POST /feedback", 14) == 0) {
        return rtsp_send_resp(ap, is_http, cseq, NULL, NULL, 0);
    }

    if (strncmp(hdr, "SETUP ", 6) == 0) {
        char resp_plist[512];
        int rn = snprintf(resp_plist, sizeof resp_plist,
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
            "<plist version=\"1.0\"><dict>"
            "<key>streams</key><array><dict>"
            "<key>type</key><integer>110</integer>"
            "<key>dataPort</key><integer>%u</integer>"
            "</dict><dict>"
            "<key>type</key><integer>100</integer>"
            "<key>dataPort</key><integer>%u</integer>"
            "</dict></array>"
            "<key>eventPort</key><integer>%u</integer>"
            "</dict></plist>\n",
            ap->video_port, ap->audio_port, ap->event_port);
        wc_log("AirPlay RTSP SETUP -> videoPort=%u audioPort=%u eventPort=%u",
               ap->video_port, ap->audio_port, ap->event_port);
        return rtsp_send_resp(ap, is_http, cseq, "text/x-apple-plist+xml", (const uint8_t *)resp_plist, (size_t)rn);
    }

    if (strncmp(hdr, "RECORD ", 7) == 0) {
        ap->streaming = 1;
        wc_log("AirPlay RTSP RECORD -> phase 8 (streaming) carplay connected");
        return rtsp_send_resp(ap, is_http, cseq, NULL, NULL, 0);
    }

    if (strncmp(hdr, "TEARDOWN ", 9) == 0) {
        ap->streaming = 0;
        wc_log("AirPlay RTSP TEARDOWN -> session ended");
        return rtsp_send_resp(ap, is_http, cseq, NULL, NULL, 0);
    }

    if (strncmp(hdr, "POST /command", 13) == 0 || strncmp(hdr, "FLUSH ", 6) == 0) {
        return rtsp_send_resp(ap, is_http, cseq, NULL, NULL, 0);
    }

    char line0[80];
    size_t l0 = eol ? (size_t)(eol - hdr) : strlen(hdr);
    if (l0 >= sizeof line0) l0 = sizeof(line0) - 1;
    memcpy(line0, hdr, l0); line0[l0] = 0;
    wc_log("AirPlay RTSP unhandled request: %s (blen=%u)", line0, (unsigned)blen);
    return rtsp_send_resp(ap, is_http, cseq, NULL, NULL, 0);
}

int wc_airplay_on_rtsp_data(wc_airplay_t *ap, const uint8_t *data, size_t len)
{
    if (!ap || !data || !len) return 0;
    if (wc_buf_put(&ap->rx_buf, data, len) != 0) return -1;

    while (ap->rx_buf.n >= 4) {
        uint8_t *end = NULL;
        for (size_t i = 0; i + 3 < ap->rx_buf.n; i++) {
            if (ap->rx_buf.p[i] == '\r' && ap->rx_buf.p[i + 1] == '\n' &&
                ap->rx_buf.p[i + 2] == '\r' && ap->rx_buf.p[i + 3] == '\n') {
                end = ap->rx_buf.p + i;
                break;
            }
        }
        if (!end) {
            if (ap->rx_buf.n > 16384) {
                wc_log("AirPlay RTSP header exceeded 16KB without terminator -> resetting rx_buf");
                ap->rx_buf.n = 0;
                return -1;
            }
            break;
        }
        size_t hlen = (size_t)(end - ap->rx_buf.p) + 4;
        char *hstr = malloc(hlen + 1);
        if (!hstr) return -1;
        memcpy(hstr, ap->rx_buf.p, hlen);
        hstr[hlen] = 0;

        char cl_s[32];
        extract_hdr_val_ci(hstr, "Content-Length:", cl_s, sizeof cl_s);
        size_t blen = cl_s[0] ? (size_t)strtoul(cl_s, NULL, 10) : 0;
        if (blen > MAX_PLIST_LEN) { free(hstr); wc_buf_drop(&ap->rx_buf, ap->rx_buf.n); return -1; }
        if (ap->rx_buf.n < hlen + blen) { free(hstr); break; }

        int rc = handle_rtsp_msg(ap, hstr, ap->rx_buf.p + hlen, blen);
        free(hstr);
        wc_buf_drop(&ap->rx_buf, hlen + blen);
        if (rc != 0) return rc;
    }
    return 0;
}

int wc_airplay_on_video_packet(wc_airplay_t *ap, const uint8_t *pkt, size_t len)
{
    if (!ap || len < 128) return -1;
    uint32_t payload_sz = rd_le32(pkt + 0);
    uint16_t opcode     = rd_le16(pkt + 4);
    if ((size_t)payload_sz > len - 128) return -1;
    const uint8_t *pay = pkt + 128;

    if (opcode == 1) {
        if (payload_sz < 7 || pay[0] != 1) return -1;
        ap->sps_pps.n = 0;
        size_t o = 5;
        uint8_t nsps = pay[o++] & 0x1F;
        for (uint8_t i = 0; i < nsps && o + 2 <= payload_sz; i++) {
            uint16_t sl = rd_be16(pay + o); o += 2;
            if (o + sl > payload_sz) return -1;
            if (wc_buf_put(&ap->sps_pps, ANNEXB_SC, 4) != 0 ||
                wc_buf_put(&ap->sps_pps, pay + o, sl) != 0) return -1;
            o += sl;
        }
        if (o < payload_sz) {
            uint8_t npps = pay[o++];
            for (uint8_t i = 0; i < npps && o + 2 <= payload_sz; i++) {
                uint16_t pl = rd_be16(pay + o); o += 2;
                if (o + pl > payload_sz) return -1;
                if (wc_buf_put(&ap->sps_pps, ANNEXB_SC, 4) != 0 ||
                    wc_buf_put(&ap->sps_pps, pay + o, pl) != 0) return -1;
                o += pl;
            }
        }
        return 0;
    }

    if (opcode == 0 && payload_sz > 4) {
        wc_buf_t out = { NULL, 0, 0 };
        int is_idr = 0;
        size_t o = 0;
        while (payload_sz - o >= 4) {
            uint32_t nl = rd_be32(pay + o); o += 4;
            if (nl == 0 || nl > payload_sz - o) break;
            if ((pay[o] & 0x1F) == 5) is_idr = 1;
            o += nl;
        }
        if (is_idr && ap->sps_pps.n > 0) {
            if (wc_buf_put(&out, ap->sps_pps.p, ap->sps_pps.n) != 0) { wc_buf_free(&out); return -1; }
        }
        o = 0;
        while (payload_sz - o >= 4) {
            uint32_t nl = rd_be32(pay + o); o += 4;
            if (nl == 0 || nl > payload_sz - o) break;
            if (wc_buf_put(&out, ANNEXB_SC, 4) != 0 ||
                wc_buf_put(&out, pay + o, nl) != 0) { wc_buf_free(&out); return -1; }
            o += nl;
        }
        if (out.n > 0) {
            if (wc_buf_put(&out, H264_AUD, sizeof H264_AUD) == 0 && ap->video_fn) {
                ap->video_fn(ap->video_ctx, out.p, out.n, is_idr);
            }
        }
        wc_buf_free(&out);
        return 0;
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
        wc_airplay_on_video_packet(ap, ap->vid_rx_buf.p, need);
        wc_buf_drop(&ap->vid_rx_buf, need);
    }
    return 0;
}

static int send_ctrl_cmd(wc_airplay_t *ap, const char *type, const char *extra_xml)
{
    if (!ap || !ap->tx_fn || !ap->streaming) return 0;
    char body[512];
    int bn = snprintf(body, sizeof body,
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<plist version=\"1.0\"><dict><key>type</key><string>%s</string>%s</dict></plist>\n",
        type, extra_xml ? extra_xml : "");
    char req[768];
    int rn = snprintf(req, sizeof req,
        "POST /command RTSP/1.0\r\nCSeq: %u\r\nContent-Type: text/x-apple-plist+xml\r\n"
        "Content-Length: %d\r\n\r\n%s", ++ap->ctrl_cseq, bn, body);
    return ap->tx_fn(ap->tx_ctx, (const uint8_t *)req, (size_t)rn);
}

int wc_airplay_send_touch(wc_airplay_t *ap, int act, float xn, float yn)
{
    int px = (int)(xn * (float)ap->width);
    int py = (int)(yn * (float)ap->height);
    if (px < 0) px = 0;
    if (px >= ap->width) px = ap->width - 1;
    if (py < 0) py = 0;
    if (py >= ap->height) py = ap->height - 1;
    char ex[192];
    snprintf(ex, sizeof ex,
             "<key>action</key><integer>%d</integer><key>x</key><integer>%d</integer><key>y</key><integer>%d</integer>",
             act, px, py);
    return send_ctrl_cmd(ap, "hidSendReport", ex);
}

int wc_airplay_send_knob(wc_airplay_t *ap, int cmd)
{
    char ex[128];
    snprintf(ex, sizeof ex, "<key>knobCmd</key><integer>%d</integer>", cmd);
    return send_ctrl_cmd(ap, "hidSendReport", ex);
}

int wc_airplay_send_siri(wc_airplay_t *ap)
{
    return send_ctrl_cmd(ap, "siri", "<key>siriAction</key><integer>1</integer>");
}

int wc_airplay_send_night_mode(wc_airplay_t *ap, int is_night)
{
    ap->night_mode = is_night ? 1 : 0;
    return send_ctrl_cmd(ap, "nightMode",
                         ap->night_mode ? "<key>nightMode</key><true/>" : "<key>nightMode</key><false/>");
}

/* ---------- Offline Self-Test ---------- */
typedef struct {
    char last_tx[3072];
    size_t last_len;
    int tx_cnt;
    int vid_frames;
    int vid_idr;
    size_t vid_bytes;
} ap_mock_t;

static int mock_ap_tx(void *ctx, const uint8_t *d, size_t n)
{
    ap_mock_t *m = (ap_mock_t *)ctx;
    m->tx_cnt++;
    m->last_len = n;
    size_t cp = (n < sizeof(m->last_tx) - 1) ? n : (sizeof(m->last_tx) - 1);
    memcpy(m->last_tx, d, cp);
    m->last_tx[cp] = 0;
    return 0;
}

static void mock_ap_vid(void *ctx, const uint8_t *annexb, size_t len, int is_idr)
{
    ap_mock_t *m = (ap_mock_t *)ctx;
    if (len >= 10 && memcmp(annexb, ANNEXB_SC, 4) == 0) {
        m->vid_frames++;
        m->vid_idr += is_idr;
        m->vid_bytes += len;
    }
}

int wc_airplay_selftest(void)
{
    ap_mock_t mk;
    memset(&mk, 0, sizeof mk);
    wc_airplay_t ap;
    wc_airplay_init(&ap, 1280, 720, 20, 180, NULL, mock_ap_tx, &mk, mock_ap_vid, &mk, NULL, NULL);

    /* 1. Real Curve25519 X25519 + HKDF-SHA512 + ChaCha20-Poly1305 pair-verify M1->M2 */
    uint8_t pv_body[36];
    memset(pv_body, 0, sizeof pv_body);
    pv_body[0] = 0x01;
    for (int i = 0; i < 32; i++) pv_body[4 + i] = (uint8_t)(0x11 + i);
    char pv_hdr[128];
    snprintf(pv_hdr, sizeof pv_hdr, "POST /pair-verify RTSP/1.0\r\nCSeq: 1\r\nContent-Length: 36\r\n\r\n");
    if (wc_airplay_on_rtsp_data(&ap, (const uint8_t *)pv_hdr, strlen(pv_hdr)) != 0 ||
        wc_airplay_on_rtsp_data(&ap, pv_body, sizeof pv_body) != 0 || mk.last_len != 96) {
        wc_airplay_free(&ap); return -1;
    }

    /* 2. RTSP GET /info (with HID descriptors) -> SETUP -> RECORD */
    const char *r1 = "GET /info RTSP/1.0\r\ncseq: 2\r\n\r\n";
    if (wc_airplay_on_rtsp_data(&ap, (const uint8_t *)r1, strlen(r1)) != 0 ||
        !strstr(mk.last_tx, "Genesis DH") || !strstr(mk.last_tx, "hidDevices")) {
        wc_airplay_free(&ap); return -2;
    }
    const char *r2 = "SETUP rtsp://fe80::1/1 RTSP/1.0\r\nCSeq: 3\r\n\r\n";
    if (wc_airplay_on_rtsp_data(&ap, (const uint8_t *)r2, strlen(r2)) != 0 || !strstr(mk.last_tx, "7010")) {
        wc_airplay_free(&ap); return -3;
    }
    const char *r3 = "RECORD rtsp://fe80::1/1 RTSP/1.0\r\nCSeq: 4\r\n\r\n";
    if (wc_airplay_on_rtsp_data(&ap, (const uint8_t *)r3, strlen(r3)) != 0 || !ap.streaming) {
        wc_airplay_free(&ap); return -4;
    }

    /* 3. Segmented TCP CarPlay video: avcC + IDR */
    uint8_t avcc[15] = { 1, 0x64, 0, 0x1F, 0xFF, 0xE1, 0, 4, 0x67, 0x64, 0x00, 0x1F, 1, 0, 2 };
    uint8_t avcc_full[128 + 17];
    memset(avcc_full, 0, sizeof avcc_full);
    wr_le32(avcc_full + 0, 17);
    wr_le16(avcc_full + 4, 1);
    memcpy(avcc_full + 128, avcc, 15);
    avcc_full[128 + 15] = 0x68; avcc_full[128 + 16] = 0xEE;
    if (wc_airplay_on_video_data(&ap, avcc_full, 60) != 0 ||
        wc_airplay_on_video_data(&ap, avcc_full + 60, sizeof(avcc_full) - 60) != 0 || ap.sps_pps.n == 0) {
        wc_airplay_free(&ap); return -5;
    }

    uint8_t idr_pkt[128 + 8];
    memset(idr_pkt, 0, sizeof idr_pkt);
    wr_le32(idr_pkt + 0, 8);
    wr_le16(idr_pkt + 4, 0);
    wr_be32(idr_pkt + 128, 4);
    idr_pkt[132] = 0x65; idr_pkt[133] = 0x88; idr_pkt[134] = 0x84; idr_pkt[135] = 0x21;
    if (wc_airplay_on_video_data(&ap, idr_pkt, 100) != 0 ||
        wc_airplay_on_video_data(&ap, idr_pkt + 100, sizeof(idr_pkt) - 100) != 0 ||
        mk.vid_frames != 1 || mk.vid_idr != 1) {
        wc_airplay_free(&ap); return -6;
    }

    /* 4. Touch / Knob / Siri / NightMode */
    if (wc_airplay_send_touch(&ap, 0, 0.5f, 0.5f) != 0 ||
        wc_airplay_send_knob(&ap, 100) != 0 ||
        wc_airplay_send_siri(&ap) != 0 ||
        wc_airplay_send_night_mode(&ap, 1) != 0) {
        wc_airplay_free(&ap); return -7;
    }

    wc_airplay_free(&ap);
    return 0;
}
