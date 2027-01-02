#ifndef WC_IAP2_H
#define WC_IAP2_H

#include <stddef.h>
#include <stdint.h>
#include "wc_common.h"
#include "wc_mfi.h"

#define IAP2_MAX_MANEUVERS 32
#define IAP2_MAX_PLAYLIST  64

typedef void (*wc_hud_emit_fn)(void *ctx, const char *line);
typedef int  (*wc_iap2_tx_fn)(void *ctx, const uint8_t *pkt, size_t len);

typedef struct {
    int valid;
    int cp_type;
    char road_hex[256];
    char cue_hex[256];
    int index;              /* number of this maneuver in the route (the table is a ring) */
} wc_iap2_man_t;

typedef struct {
    /* Link-layer state */
    uint8_t tx_seq;
    uint8_t rx_ack;
    uint8_t ctrl_sess_id;
    int link_up;
    int auth_ok;
    volatile int ident_ok;
    int ident_level;        /* 0=full, 1=HUD+CarPlay only, 2=bare minimal */
    int rgi_started;
    int np_started;
    int ml_started;

    /* Wired CarPlay network endpoint advertised in 0x4301 (CarPlayStartSession) */
    char wired_ip6[64];
    uint16_t airplay_port;
    uint8_t usb_mux_if;
    char acc_id[24];        /* 0x4301 pid 3: our MAC on the iPhone's NCM link (iMACAddress) */
    char acc_pk_hex[65];    /* 0x4301 pid 4: HAP Ed25519 public key, lower-case hex */
    unsigned acc_gen;       /* identity generation: part of the serial number in IdentificationInformation */
    char acc_srcvers[16];   /* 0x4301 pid 5: same as /info sourceVersion */
    int cp_start_avail;
    uint64_t cp_start_sent_ms;
    uint8_t cp_start_seq;
    int cp_start_acked;
    int cp_start_resent;

    /* Route guidance subscription: 0x5200 has no reply, so it is repeated until real guidance data arrives */
    uint64_t rg_sub_ms;     /* time of the last 0x5200 */
    int rg_sub_cnt;         /* how many were sent */
    int rg_data;            /* 1 = the iPhone has sent a route state, a maneuver or the source information */
    int rg_src_ok;          /* -1 unknown, 0 = the navigation app gives no route guidance, 1 = it does */
    char rg_src[64];        /* name of the navigation app */
    unsigned rg_msgs;       /* 0x5201 + 0x5202 received (the first ones are logged in full) */
    unsigned np_msgs;       /* now playing updates of this session (log limit) */

    /* HUD RouteGuidance join state (0x5200..0x5203) */
    int rg_state;
    int cur_man_idx;
    long dist_m;
    long dest_m;
    long dest_sec;
    char dest_hex[256];
    char eta_hex[256];
    wc_iap2_man_t mans[IAP2_MAX_MANEUVERS];

    /* Stock Cluster/HUD NowPlaying (0x5000..0x5002) & MediaLibrary/Playlist (0x4C00..0x4C04) */
    char np_title_hex[256];
    char np_artist_hex[256];
    char np_album_hex[256];
    char np_playlist_hex[256];
    char np_app_hex[128];
    long np_dur_sec;
    long np_elapsed_sec;
    int  np_status;          /* 1=STOPPED, 2=PLAYING, 3=PAUSED */
    char ml_uid[128];
    char ml_name[128];
    int  ml_track_count;
    char playlist_path[128];

    /* Callbacks & MFi signer */
    wc_mfi_t *mfi;
    wc_iap2_tx_fn tx_fn;
    void *tx_ctx;
    wc_hud_emit_fn hud_fn;
    void *hud_ctx;
} wc_iap2_t;

void wc_iap2_init(wc_iap2_t *st, wc_mfi_t *mfi, wc_iap2_tx_fn tx_fn, void *tx_ctx,
                  wc_hud_emit_fn hud_fn, void *hud_ctx);
void wc_iap2_set_wired_endpoint(wc_iap2_t *st, const uint8_t local_ip6[16], uint16_t airplay_port, uint8_t mux_if);
/* Accessory identity carried in 0x4301; call after every wc_iap2_init() (which clears it) */
void wc_iap2_set_wired_identity(wc_iap2_t *st, const char *dev_id, const uint8_t pk[32], const char *srcvers);
/* 1 = repeat 0x4301 now. At most once per offer: 2s of silence if the NCM link opened after 0x4301,
 * 10s if it was open before (the iPhone's own ~7s of connection attempts must be over) */
int wc_iap2_cp_resend_due(uint64_t now_ms, uint64_t sent_ms, uint64_t link_open_ms, int resent, int syn_seen);
uint8_t wc_iap2_cksum(const uint8_t *buf, size_t len);

/* Repeat StartRouteGuidanceUpdates (0x5200) when due; call about 4 times a second from the thread that owns the link */
int wc_iap2_rg_tick(wc_iap2_t *st, uint64_t now_ms);

/* Initiate iAP2 Link SYN (0xFF 0x5A) */
int wc_iap2_send_syn(wc_iap2_t *st);

/* Send CarPlayStartSession (0x4301) advertising local IPv6, AirPlay port and accessory identity */
int wc_iap2_send_cp_start(wc_iap2_t *st);

/* Feed one complete iAP2 Link packet (starting with 0xFF 0x5A). Drives auth -> ident -> 0x5200/0x5000/0x4C00 -> live HUD & Media! */
int wc_iap2_on_link_packet(wc_iap2_t *st, const uint8_t *pkt, size_t len);

/* Feed arbitrary stream bytes from com.apple.carkit.service; reassembles 0xFF 0x5A packets. */
int wc_iap2_feed_stream(wc_iap2_t *st, wc_buf_t *rxbuf, const uint8_t *data, size_t len);

/* Feed one raw iAP2 Control Session message (starting with 0x40 0x40) directly. */
int wc_iap2_on_ctrl_msg(wc_iap2_t *st, const uint8_t *msg, size_t len);

/* Built-in offline tests (HUD TBT + NowPlaying mmeta/mstat + MediaLibrary playlist) */
int wc_iap2_selftest_hud(wc_hud_emit_fn emit, void *ctx);
int wc_iap2_selftest_full_session(void);

#endif
