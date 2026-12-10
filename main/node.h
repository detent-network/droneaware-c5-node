#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

/* The server keys on this: "c5node-0." was the beta (TEST badge, no health
 * alerts); from "c5node-1." a node is a full member. Keep the prefix stable. */
#define FW_VERSION   "c5node-1.0.0"

/* Version of the feeder agreement text embedded in agreement.txt (copied
 * verbatim from install.sh's show_terms; keep the two in sync). */
#define AGREEMENT_VERSION "1.0"
#define TAG          "c5node"

/* Hostnames, never IPs. The fallback is a second domain on a different
 * registrar: on 2026-09-30 the primary was suspended at the registrar
 * while the server stayed healthy. */
#define API_PRIMARY  "https://api.droneaware.io/api"
#define API_FALLBACK "https://detent.network/api"
/* Where board A looks for firmware updates: the install page's folder.
 * Until 1.0 this was /c5-beta/firmware, which stays online frozen at 1.0, so
 * a beta board updates to 1.0 from there and then looks here. */
#define FW_PRIMARY   "https://droneaware.io/c5/firmware"
#define FW_FALLBACK  "https://detent.network/c5/firmware"

/* Identity, filled in at boot. node_id is derived from the MAC so it is
 * unique without asking the user; they rename the node in My Nodes. */
extern char g_node_id[16];
extern char g_model[64];
extern char g_mac[18];

/* ---- Persistent config (NVS) --------------------------------------------- */

/* Up to three saved Wi-Fi networks, named for what they're for: these nodes
 * move around with their owners. When more than one is in range the board
 * joins home first, then work, then the phone hotspot, which spends mobile
 * data. A board saved before 0.9.0 had one network; it loads as home. */
#define WIFI_SLOTS 3
enum { SLOT_HOME, SLOT_MOBILE, SLOT_WORK };
extern const char *const SLOT_NAME[WIFI_SLOTS];     /* "home", "mobile", "work" */
extern const uint8_t SLOT_ORDER[WIFI_SLOTS];        /* join preference */

typedef struct {
    char ssid[33];
    char pass[65];
} wifi_net_t;

typedef struct {
    wifi_net_t net[WIFI_SLOTS];
    char cred[256];      /* node_credential from /node/enroll */
} node_cfg_t;

bool      cfg_load(node_cfg_t *c);        /* true when enrolled */
esp_err_t cfg_save(const node_cfg_t *c);
void      cfg_erase(void);
int       cfg_saved_count(const node_cfg_t *c);
int       slot_from_name(const char *name);   /* -1 if not a slot name */

/* ---- DroneAware API ------------------------------------------------------- */

/* POST JSON to <base><path>. Returns the HTTP status, or -1 when no answer
 * came back at all (DNS, connect or TLS failure). resp, if given, receives
 * the start of the body, NUL-terminated.
 *
 * try_both: on a transport failure, retry once on the other host. Used for
 * enrollment, where the user is waiting. Background traffic leaves it off
 * and api_post moves hosts itself after repeated failures, so one request
 * never hits both. */
int  api_post(const char *path, const char *json, const char *token,
              char *resp, size_t resp_len, bool try_both);
const char *api_base(void);
const char *api_failure(int host);     /* 0 primary, 1 fallback: why it last gave no answer */

/* POST to a full URL (the ingest target). idem_key, if given, is sent as
 * Idempotency-Key. Same return convention as api_post. */
int  http_post_url(const char *url, const char *json, const char *token,
                   const char *idem_key, char *resp, size_t resp_len);

/* POST a batch to the production /ingest on the kept-alive API connection. */
int  api_ingest(const char *json, const char *token, const char *idem_key, char *resp, size_t resp_len);

/* Close the API connection but keep the TLS session for the next connect
 * (call when leaving the network); api_close() forgets the session too. */
void api_disconnect(void);
void api_close(void);

/* Reach both hosts over TLS and print what each answered. A JSON reply of
 * any status proves the certificate chain validated. */
void api_check_hosts(void);

size_t json_escape(char *dst, size_t n, const char *src);
bool   json_get_str(const char *json, const char *key, char *out, size_t n);
int    json_get_bool(const char *json, const char *key);   /* 1, 0, or -1 if absent */

/* ---- Capture (capture.c) --------------------------------------------------- */

enum { EV_BEACON, EV_NAN, EV_BLE };
enum { STRAT_TAIL25_27, STRAT_TAIL25_26, STRAT_RAW25, STRAT_PACK };

/* One ring item: this header, then `len` bytes of data. For BLE the data is
 * the service data after the UUID, and the RID payload is rid_len bytes at
 * rid_off within it. */
typedef struct {
    int64_t  us;          /* capture time, board uptime in microseconds */
    uint8_t  radio, ch;
    int8_t   rssi, txp;   /* txp: BLE tx power, 127 = not reported */
    uint8_t  phy;         /* BLE: 0 legacy, 1 extended 1M, 3 extended coded */
    uint8_t  strat, rid_off, rid_len;
    uint8_t  mac[6];
    uint16_t len;
} evt_hdr_t;

typedef struct {
    uint32_t events, dropped, ble_adv, mgmt, camps, unrecognised;
} capture_stats_t;

enum { CAPTURE_ALL, CAPTURE_WIFI_ONLY, CAPTURE_BLE_ONLY };

void  capture_set_mode(int mode);    /* before capture_run; ALL by default */
void  capture_init(void);
void  capture_run(void);
void  capture_pause(void);
bool  capture_camping(void);
int   capture_fill_pct(void);
void *capture_take(size_t *len);     /* next ring item or NULL */
void  capture_return(void *item, size_t len);
void  capture_stats(capture_stats_t *s);
int   capture_queued(void);              /* events waiting in the ring */
bool  capture_ble_ready(void);
void  capture_inject(const evt_hdr_t *h, const uint8_t *data);   /* partner board's events */

/* ---- Two-board link (link.c) ---------------------------------------------- */

enum { LINK_OFF, LINK_A, LINK_B };

typedef struct {
    uint8_t role, tx, rx;
} link_cfg_t;

/* Sent by board B every 2 s; packed so it never depends on padding. Once
 * boards update each other, the two ends can run different versions: only
 * ever ADD fields at the end, and accept anything from LINK_STATUS_MIN up. */
typedef struct __attribute__((packed)) {
    int64_t  now_us;       /* sender's clock, so A can line it up with its own */
    uint32_t uptime_s, events, dropped, mgmt, tracks;
    uint8_t  tracking;
    uint8_t  mac[6];
    char     fw[24];
    /* 0.8.0 */
    char     slot[8];      /* app partition running, "ota_0" or "ota_1" */
    char     build[9];     /* first 8 hex digits of the build's ELF SHA-256 */
} link_status_t;
#define LINK_STATUS_MIN 59 /* size up to and including fw[] (0.7.3) */

bool link_cfg_load(link_cfg_t *c);          /* true when a role is set */
bool link_cfg_set(const char *args);        /* "off" | "a <tx> <rx>" | "b <tx> <rx>" */
void link_role_from_installer(void);       /* apply the role the browser installer wrote */
void link_a_start(const link_cfg_t *c);
void link_b_start(const link_cfg_t *c);
bool link_partner(link_status_t *out, int64_t *age_us);
bool link_partner_alive(void);
void link_print_status(void);
void link_send_led(bool on);                /* board A: tell the partner */
void link_ota_start(void);                  /* board A: copy this firmware to the partner */
bool link_ota_busy(void);
bool uplink_batch_park(void);      /* lend the upload buffer's memory to a firmware download */
void uplink_batch_unpark(void);
const char *fw_slot(void);                  /* "ota_0" / "ota_1" */
const char *fw_build(void);                 /* 8 hex digits identifying the build */

/* ---- Internet updates (fwupdate.c) ------------------------------------------ */

void fwupdate_init(void);                  /* at start: is this firmware on trial? */
bool fwupdate_due(void);
void fwupdate_run(void);                   /* connected: check, and install if newer (restarts) */
void fwupdate_tick(void);                  /* goes back to the old firmware when a trial runs out */
void fwupdate_server_ok(void);             /* a heartbeat was answered: keep trial firmware */
bool fwupdate_on_trial(void);
void fwupdate_check_soon(void);
void fwupdate_set_auto(bool on);          /* "auto_update" from each 2xx heartbeat reply */
bool fwupdate_auto(void);                 /* the owner turned automatic updates on in My Nodes */
void fwupdate_set_test_host(const char *base);   /* console, bench only */
const char *fwupdate_state(void);

/* ---- Board model (board.c) -------------------------------------------------- */

enum { BOARD_LED_NONE, BOARD_LED_RGB, BOARD_LED_SINGLE };

typedef struct {
    const char *id, *name;
    uint8_t led;            /* BOARD_LED_*: a WS2812 color LED, one plain LED, or none */
    int8_t  led_gpio;
    bool    led_active_low;
} board_t;

const board_t *board(void);                /* this board; a KITC-A unless told otherwise */
bool board_set(const char *id);            /* saved in NVS; false if the id is unknown */
void board_list(void);                     /* print the known ids */

/* ---- Status LED (led.c) ----------------------------------------------------- */

enum { LED_BTN_NONE, LED_BTN_WIFI, LED_BTN_DEAD, LED_BTN_RESET };

void led_set(uint8_t r, uint8_t g, uint8_t b);
void led_test_start(void);
void led_start(int role);                  /* status light; role = LINK_* */
void led_manual(bool on);                  /* console owns the LED */
void led_button(int stage);
void led_note_setup(bool open);
void led_note_wifi(bool ok);
void led_note_server(bool ok);
void led_note_partner(bool ok);
void led_note_ble(bool ok);
void led_note_detection(void);
bool led_enabled(void);
void led_set_enabled(bool on, bool confirm);   /* persisted; confirm = blink to acknowledge */

/* ---- Modes ---------------------------------------------------------------- */

/* NULL: set up and enroll a new node. An enrolled node's config: change
 * its Wi-Fi only, keeping the credential. */
void setup_mode_start(const node_cfg_t *existing, bool retry_old);

/* Restart into the Wi-Fi change setup network (main.c). retry_old: keep
 * trying the saved network meanwhile and go back to normal if it answers,
 * for the automatic fallback (it may only have been down). Not for a BOOT
 * press: the owner may be setting up a new network while the old one is
 * still in range. */
void request_wifi_setup(const char *why, bool retry_old);

/* True when this boot followed a real power-up (or the reset pin), as
 * opposed to a software restart: only that may open the setup network
 * by itself. */
bool boot_was_power_on(void);

/* Run mode (uplink.c) */
void uplink_start(const node_cfg_t *cfg, const link_cfg_t *link);
void uplink_print_status(void);
void uplink_force_heartbeat(void);
bool uplink_set_ingest(const char *arg);   /* "off", "prod" or an http:// test URL */
bool uplink_set_band(const char *arg);     /* "auto", "5g" or "2g" */
