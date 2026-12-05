/*
 * Run mode for a single board: one radio both captures and uploads, and a
 * station connected to the home network can't leave that network's channel.
 * So the board alternates:
 *
 *   capture  ~30 s off the network (longer while camped on an aircraft, up
 *            to 45 s; shorter if the event ring is filling up)
 *   upload   rejoin the home network, post queued events, send heartbeats
 *            when due, leave again
 *
 * Uploads follow the uptime-clock contract agreed with the server: the board
 * has no wall clock, so each batch carries `boot_id` and `sent_uptime_s`
 * (re-stamped on every attempt) and each event `observed_monotonic`; the
 * server rebases them. A batch keeps its Idempotency-Key across retries.
 *
 * Uploads go to production /ingest unless told otherwise: a board with no
 * saved setting (a fresh install, or after a factory reset) uploads. Only the
 * console "ingest off" stops it, and "ingest <http://url>" sends to a test
 * receiver instead. Until 0.9.2 the default was off, so boards installed from
 * the browser never sent a detection.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"

#include "driver/temperature_sensor.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "nvs.h"
#include "soc/soc_caps.h"

#include "node.h"

#define CAPTURE_MS      30000
#define MAX_DEFER_MS    45000   /* longest a camp may postpone an upload */
#define FLUSH_PCT       75      /* upload early once the ring is this full */
#define HEARTBEAT_MS    60000
#define CONNECT_MS      10000
#define UPLOAD_MS       8000    /* most time one upload phase spends posting */
#define BATCH_EVENTS    60      /* a busy 5 s of Wi-Fi fits in one POST */
#define BATCH_BYTES     12000
#define BATCH_HEAD      200     /* room in front of the events for the request envelope */
#define EVENT_MAX       1700

#define NET_UP    BIT0
#define LINK_DOWN BIT1

static node_cfg_t s_cfg;
static EventGroupHandle_t s_net;
static esp_netif_t *s_sta;
static temperature_sensor_handle_t s_tsens;

static char s_ingest[128];          /* base URL, "" = uploads off */
static char s_boot_id[17];
static uint32_t s_batch_seq;
static uint8_t s_ap_bssid[6], s_ap_ch;
static bool s_ap_known;
static int s_ap_slot = SLOT_HOME;      /* the saved network the chosen access point belongs to */
static int s_cur_slot = -1;            /* the one joined last, -1 before the first join */
static int s_blind_slot = -1;          /* when no scan finds any: which one to try next */
enum { UPLINK_AUTO, UPLINK_5G, UPLINK_2G };
static uint8_t s_uplink_band;       /* console "uplinkband"; a test override, auto by default */
static const char *BAND_NAME[] = { "auto", "5 GHz only", "2.4 GHz only" };
static volatile bool s_in_phase;    /* connected for an upload phase */
static uint32_t s_phase_drops;

/* The batch being delivered. It stays here, with its key, until the server
 * takes it, so a retry resends exactly the same events. */
static char  *s_batch;
static size_t s_batch_len;
static int    s_batch_n;
static char   s_batch_key[40];
static int    s_batch_rows;         /* rows the server will store: a BT5 pack is one per message */

/* Pacing the server asks for, learned from its replies (never assumed):
 * upload_budget.events_per_min caps stored rows per minute, and
 * next_batch_after_ms asks for a pause. */
static long    s_budget_rows_min;   /* 0 = not told yet */
static int64_t s_hold_until_us;
#define RATE_SLOTS 32
static struct { int64_t us; int rows; } s_rate[RATE_SLOTS];
static int s_rate_i;

static bool ingest_prod(void) { return !strcmp(s_ingest, "prod"); }

static int rows_last_minute(void)
{
    int64_t cut = esp_timer_get_time() - 60000000LL;
    int n = 0;
    for (int i = 0; i < RATE_SLOTS; i++)
        if (s_rate[i].us > cut) n += s_rate[i].rows;
    return n;
}

static volatile bool s_force_hb;
static uint32_t s_fail_streak;      /* upload phases in a row that failed */
static uint32_t s_sent, s_discarded, s_rejected, s_phases, s_connect_fails;
static uint64_t s_offair_us;
static int64_t s_capture_start_us, s_last_phase_us, s_last_hb_us;
static int s_last_hb_status, s_last_ingest_status;
static capture_stats_t s_hb_prev;
static link_cfg_t s_link;
static uint32_t s_partner_mgmt_prev;
/* Board A: upload every 5 s, or sooner once this many events are waiting.
 * Don't shorten this without checking with DroneAware first. */
#define LINKED_UPLOAD_MS     5000
#define LINKED_EARLY_EVENTS  200

/* ---- Network ------------------------------------------------------------- */

static void on_net_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        /* A drop while an upload is under way is the network's doing (band
         * steering, roaming, interference), not ours: worth knowing why. */
        if (s_in_phase && (xEventGroupGetBits(s_net) & NET_UP)) {
            s_phase_drops++;
            ESP_LOGW(TAG, "link dropped during upload, reason %d",
                     ((wifi_event_sta_disconnected_t *)data)->reason);
        }
        xEventGroupClearBits(s_net, NET_UP);
        xEventGroupSetBits(s_net, LINK_DOWN);
        if (s_in_phase && s_link.role == LINK_A) led_note_wifi(false);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        xEventGroupSetBits(s_net, NET_UP);
    }
}

/* Which access point to use. Many nodes will sit in attics or on phone
 * hotspots, where 2.4 GHz is the only usable link, so 5 GHz wins only when
 * it is clearly good; otherwise the strongest signal on either band does.
 * ESP-IDF's default instead joins the FIRST match it hears, which on a mesh
 * network left a test board on a weak 2.4 GHz radio with a strong 5 GHz one
 * in range, and the cached BSSID kept it there. */
#define PREFER_5G_DBM   (-67)
#define RECHOOSE_US     (30LL * 60 * 1000000)   /* look again every 30 min */

static int64_t s_ap_chosen_us;

static void set_band(bool for_uplink)
{
#if SOC_WIFI_SUPPORT_5G
    /* The sweep needs both bands; only the uplink is ever restricted. */
    wifi_band_mode_t m = WIFI_BAND_MODE_AUTO;
    if (for_uplink && s_uplink_band == UPLINK_5G) m = WIFI_BAND_MODE_5G_ONLY;
    if (for_uplink && s_uplink_band == UPLINK_2G) m = WIFI_BAND_MODE_2G_ONLY;
    esp_wifi_set_band_mode(m);
#endif
}

/* Best access point for one saved network among scan records: a 5 GHz one
 * that's strong enough, else whichever band is stronger. -1 if none. */
static int best_ap(const wifi_ap_record_t *r, int n, const char *ssid, int *b2_out, int *b5_out)
{
    int b5 = -1, b2 = -1;
    for (int i = 0; i < n; i++) {
        if (strcmp((const char *)r[i].ssid, ssid)) continue;
        int *best = r[i].primary > 14 ? &b5 : &b2;
        if (*best < 0 || r[i].rssi > r[*best].rssi) *best = i;
    }
    *b2_out = b2;
    *b5_out = b5;
    if (b5 >= 0 && r[b5].rssi >= PREFER_5G_DBM) return b5;
    if (b2 >= 0 && b5 >= 0) return r[b2].rssi >= r[b5].rssi ? b2 : b5;
    return b2 >= 0 ? b2 : b5;
}

/* Scan and fill r; ssid NULL for every network, or one name to also find it
 * when hidden. Returns the record count. */
static int scan(wifi_ap_record_t *r, uint16_t cap, const char *ssid)
{
    wifi_scan_config_t sc = { .ssid = (uint8_t *)ssid, .show_hidden = true };
    if (esp_wifi_scan_start(&sc, true) != ESP_OK) return 0;
    uint16_t n = cap;
    esp_wifi_scan_get_ap_records(&n, r);
    return n;
}

/* Choose a saved network and access point. One scan finds every network
 * that announces its name; the first saved one in preference order wins.
 * Only if none shows up, look for each by name, which finds hidden ones. */
#define SCAN_RECS 32
static bool choose_ap(void)
{
    wifi_ap_record_t *r = calloc(SCAN_RECS, sizeof *r);
    if (!r) return false;
    int pick = -1, slot = -1, b2 = -1, b5 = -1, n = scan(r, SCAN_RECS, NULL);
    for (int k = 0; k < WIFI_SLOTS && pick < 0; k++) {
        slot = SLOT_ORDER[k];
        if (s_cfg.net[slot].ssid[0]) pick = best_ap(r, n, s_cfg.net[slot].ssid, &b2, &b5);
    }
    for (int k = 0; k < WIFI_SLOTS && pick < 0; k++) {
        slot = SLOT_ORDER[k];
        if (!s_cfg.net[slot].ssid[0]) continue;
        n = scan(r, SCAN_RECS, s_cfg.net[slot].ssid);
        pick = best_ap(r, n, s_cfg.net[slot].ssid, &b2, &b5);
    }
    if (pick >= 0) {
        memcpy(s_ap_bssid, r[pick].bssid, 6);
        s_ap_ch = r[pick].primary;
        s_ap_slot = slot;
        s_ap_known = true;
        s_ap_chosen_us = esp_timer_get_time();
        ESP_LOGI(TAG, "chose %s \"%s\" on %s GHz ch%u rssi %d (best 2.4: %d, best 5: %d dBm)",
                 SLOT_NAME[slot], s_cfg.net[slot].ssid, s_ap_ch > 14 ? "5" : "2.4", s_ap_ch, r[pick].rssi,
                 b2 >= 0 ? r[b2].rssi : 0, b5 >= 0 ? r[b5].rssi : 0);
    }
    free(r);
    return pick >= 0;
}

/* True when a saved network the board prefers over the one it's on is in
 * range. A short scan while connected; uploads may miss one round. */
static bool better_network_in_range(void)
{
    if (s_cur_slot < 0) return false;
    int rank = 0;
    while (rank < WIFI_SLOTS && SLOT_ORDER[rank] != s_cur_slot) rank++;
    bool any = false;
    for (int k = 0; k < rank; k++) any |= s_cfg.net[SLOT_ORDER[k]].ssid[0] != 0;
    if (!any) return false;                   /* already on the best one saved */
    wifi_ap_record_t *r = calloc(SCAN_RECS, sizeof *r);
    if (!r) return false;
    int n = scan(r, SCAN_RECS, NULL), b2, b5;
    bool better = false;
    for (int k = 0; k < rank && !better; k++) {
        const char *ssid = s_cfg.net[SLOT_ORDER[k]].ssid;
        better = ssid[0] && best_ap(r, n, ssid, &b2, &b5) >= 0;
    }
    free(r);
    return better;
}

/* Join a saved network on the chosen access point. If that fails (it moved
 * channel or went away), choose again and make one more try. When no scan
 * finds any saved network, try them in turn without one, in case the scan
 * missed it. */
static bool link_up(void)
{
    set_band(true);
    if (s_ap_known && esp_timer_get_time() - s_ap_chosen_us > RECHOOSE_US) s_ap_known = false;
    if (!s_ap_known) choose_ap();

    int slot = s_ap_slot;
    if (!s_ap_known) {
        for (int k = 0; k < WIFI_SLOTS; k++) {
            s_blind_slot = (s_blind_slot + 1) % WIFI_SLOTS;
            if (s_cfg.net[s_blind_slot].ssid[0]) break;
        }
        slot = s_blind_slot;
    }
    wifi_config_t w = { 0 };
    strlcpy((char *)w.sta.ssid, s_cfg.net[slot].ssid, sizeof w.sta.ssid);
    strlcpy((char *)w.sta.password, s_cfg.net[slot].pass, sizeof w.sta.password);
    if (s_ap_known) {
        w.sta.bssid_set = true;
        memcpy(w.sta.bssid, s_ap_bssid, 6);
        w.sta.channel = s_ap_ch;
    }
    esp_wifi_set_config(WIFI_IF_STA, &w);
    xEventGroupClearBits(s_net, NET_UP | LINK_DOWN);
    esp_wifi_connect();
    EventBits_t b = xEventGroupWaitBits(s_net, NET_UP | LINK_DOWN, pdFALSE, pdFALSE,
                                        pdMS_TO_TICKS(CONNECT_MS));
    if (b & NET_UP) {
        /* Dozing between beacons delays and drops incoming packets, and the
         * board is only connected for a second or two at a time. */
        esp_err_t ps_err = esp_wifi_set_ps(WIFI_PS_NONE);
        wifi_ap_record_t ap;
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            wifi_ps_type_t ps = WIFI_PS_NONE;
            esp_wifi_get_ps(&ps);
            ESP_LOGI(TAG, "joined %02x:%02x:%02x:%02x:%02x:%02x ch%u (%s GHz) rssi %d, power save %s%s",
                     ap.bssid[0], ap.bssid[1], ap.bssid[2], ap.bssid[3], ap.bssid[4], ap.bssid[5],
                     ap.primary, ap.primary > 14 ? "5" : "2.4", ap.rssi,
                     ps == WIFI_PS_NONE ? "off" : ps == WIFI_PS_MIN_MODEM ? "min-modem" : "max-modem",
                     ps_err == ESP_OK ? "" : " (couldn't turn it off)");
        }
        if (s_cur_slot != slot)
            ESP_LOGI(TAG, "on the %s network \"%s\"", SLOT_NAME[slot], s_cfg.net[slot].ssid);
        s_cur_slot = slot;
        s_in_phase = true;
        led_note_wifi(true);
        return true;
    }
    esp_wifi_disconnect();
    if (s_ap_known) {
        s_ap_known = false;
        vTaskDelay(pdMS_TO_TICKS(200));
        return link_up();
    }
    led_note_wifi(false);
    return false;
}

static void link_down(void)
{
    s_in_phase = false;
    api_disconnect();
    xEventGroupClearBits(s_net, LINK_DOWN);
    if (esp_wifi_disconnect() == ESP_OK)
        xEventGroupWaitBits(s_net, LINK_DOWN, pdFALSE, pdTRUE, pdMS_TO_TICKS(1000));
    esp_wifi_set_ps(WIFI_PS_MIN_MODEM);   /* the default, which Bluetooth coexistence expects */
    set_band(false);
}

/* ---- Events to JSON ------------------------------------------------------ */

static void hex(char *o, const uint8_t *p, int n, bool upper)
{
    const char *H = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    for (int i = 0; i < n; i++) {
        o[2 * i] = H[p[i] >> 4];
        o[2 * i + 1] = H[p[i] & 0xF];
    }
    o[2 * n] = 0;
}

/* Field names and hex case follow ble_feeder / wifi_feeder exactly, minus
 * the wall-clock fields the contract says to leave out. ble_phy is new. */
static int event_json(char *o, size_t cap, const evt_hdr_t *h, const uint8_t *d)
{
    static char a[2 * 255 + 1], b[2 * 255 + 1];
    double t = h->us / 1e6;
    if (h->radio != EV_BLE) {
        hex(a, d, h->len, true);
        return snprintf(o, cap,
            "{\"node_id\":\"%s\",\"observed_monotonic\":%.3f,\"radio\":\"%s\","
            "\"mac\":\"%02x:%02x:%02x:%02x:%02x:%02x\",\"rssi\":%d,\"channel\":%u,\"payload\":\"%s\"}",
            g_node_id, t, h->radio == EV_NAN ? "wifi_nan" : "wifi_beacon",
            h->mac[0], h->mac[1], h->mac[2], h->mac[3], h->mac[4], h->mac[5], h->rssi, h->ch, a);
    }
    static const char *STRAT[] = { "tail25_of_27", "tail25_of_26", "raw25", "pack" };
    const char *phy = h->phy == 0 ? "legacy" : h->phy == 3 ? "coded" : h->phy == 2 ? "2m" : "1m";
    char txp[8] = "null";
    if (h->txp != 127) snprintf(txp, sizeof txp, "%d", h->txp);
    hex(a, d, h->len, false);
    hex(b, d + h->rid_off, h->rid_len, false);
    return snprintf(o, cap,
        "{\"node_id\":\"%s\",\"observed_monotonic\":%.3f,\"radio\":\"ble\","
        "\"source_mac\":\"%02X:%02X:%02X:%02X:%02X:%02X\",\"source_name\":null,\"rssi\":%d,"
        "\"channel\":null,\"tx_power\":%s,\"service_uuid\":\"0000fffa-0000-1000-8000-00805f9b34fb\","
        "\"service_data_hex\":\"%s\",\"service_data_len\":%u,\"rid_payload_hex\":\"%s\","
        "\"rid_payload_strategy\":\"%s\",\"adapter\":\"esp32c5\",\"ble_phy\":\"%s\"}",
        g_node_id, t, h->mac[0], h->mac[1], h->mac[2], h->mac[3], h->mac[4], h->mac[5],
        h->rssi, txp, a, h->len, b, STRAT[h->strat], phy);
}

/* The firmware download borrows this buffer's memory when it is short (see
 * fwupdate.c). Only while no batch is waiting to be sent, and only from the
 * uplink task, which is the one that fills it. */
bool uplink_batch_park(void)
{
    if (!s_batch || s_batch_n) return false;
    free(s_batch);
    s_batch = NULL;
    return true;
}

void uplink_batch_unpark(void)
{
    if (s_batch) return;
    s_batch = malloc(BATCH_HEAD + BATCH_BYTES);
    s_batch_len = 0;
    s_batch_n = 0;
    if (!s_batch) {
        /* Without it nothing can be uploaded; a restart takes it first again. */
        ESP_LOGE(TAG, "couldn't take the upload buffer back; restarting");
        vTaskDelay(pdMS_TO_TICKS(300));
        esp_restart();
    }
}

static bool build_batch(int max)
{
    static char ev[EVENT_MAX];
    if (!s_batch) return false;
    char *evs = s_batch + BATCH_HEAD;
    s_batch_len = 0;
    s_batch_n = 0;
    s_batch_rows = 0;
    while (s_batch_n < BATCH_EVENTS && s_batch_n < max && s_batch_len + EVENT_MAX + 1 < BATCH_BYTES) {
        size_t ilen;
        uint8_t *it = capture_take(&ilen);
        if (!it) break;
        const evt_hdr_t *eh = (const evt_hdr_t *)it;
        const uint8_t *ed = it + sizeof(evt_hdr_t);
        int rows = (eh->radio == EV_BLE && eh->strat == STRAT_PACK && eh->rid_len >= 3) ? ed[eh->rid_off + 2] : 1;
        int n = event_json(ev, sizeof ev, eh, ed);
        capture_return(it, ilen);
        if (n <= 0 || n >= (int)sizeof ev) continue;
        s_batch_rows += rows;
        if (s_batch_n) evs[s_batch_len++] = ',';
        memcpy(evs + s_batch_len, ev, n);
        s_batch_len += n;
        s_batch_n++;
    }
    if (s_batch_n) snprintf(s_batch_key, sizeof s_batch_key, "%s-%lu", s_boot_id, (unsigned long)++s_batch_seq);
    return s_batch_n > 0;
}

static long json_num(const char *json, const char *key)
{
    char pat[48];
    snprintf(pat, sizeof pat, "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p || !(p = strchr(p + strlen(pat), ':'))) return 0;
    return strtol(p + 1, NULL, 10);
}

/* Log a held batch once per cause, not once per pass. */
static void note_hold(const char *why)
{
    static const char *s_last_why;
    if (why && why != s_last_why)
        ESP_LOGW(TAG, "holding %d queued events: %s", s_batch_n, why);
    s_last_why = why;
}

static int send_batch(void)
{
    char url[160], resp[256], head[BATCH_HEAD];
    if (esp_timer_get_time() < s_hold_until_us) {
        note_hold("server asked for a pause");
        return 1;
    }
    if (s_budget_rows_min && rows_last_minute() + s_batch_rows > s_budget_rows_min) {
        note_hold("upload budget");
        return 1;                                                    /* keep it for the next phase */
    }
    note_hold(NULL);
    snprintf(url, sizeof url, "%s/ingest", s_ingest);
    /* Stamped as late as possible, and again on every retry. The envelope goes
     * straight in front of the events: no allocation here, because on a heap
     * split up by a live TLS connection even 4 KB can fail. That silently
     * stopped all uploads on 2026-11-06. */
    int hl = snprintf(head, sizeof head, "{\"node_id\":\"%s\",\"boot_id\":\"%s\",\"sent_uptime_s\":%.3f,\"events\":[",
                      g_node_id, s_boot_id, esp_timer_get_time() / 1e6);
    if (hl <= 0 || hl >= (int)sizeof head) return 1;
    char *body = s_batch + BATCH_HEAD - hl;
    memcpy(body, head, hl);
    memcpy(s_batch + BATCH_HEAD + s_batch_len, "]}", 3);
    int st = ingest_prod() ? api_ingest(body, s_cfg.cred, s_batch_key, resp, sizeof resp)
                           : http_post_url(url, body, s_cfg.cred, s_batch_key, resp, sizeof resp);
    s_last_ingest_status = st;
    if (ingest_prod()) led_note_server(st > 0);
    long budget = json_num(resp, "events_per_min");
    if (budget > 0) s_budget_rows_min = budget;
    long wait_ms = json_num(resp, "next_batch_after_ms");
    if (wait_ms > 0) s_hold_until_us = esp_timer_get_time() + wait_ms * 1000LL;
    if (st >= 200 && st < 300) {
        s_sent += s_batch_n;
        s_rate[s_rate_i].us = esp_timer_get_time();
        s_rate[s_rate_i].rows = s_batch_rows;
        s_rate_i = (s_rate_i + 1) % RATE_SLOTS;
        s_batch_n = 0;
        return wait_ms > 0;                                          /* stop if asked to wait */
    }
    if (st == 429 || st >= 500 || st < 0) return 1;                /* keep it; retry next phase */
    ESP_LOGW(TAG, "ingest refused batch %s (HTTP %d): %.120s", s_batch_key, st, resp);
    s_rejected += s_batch_n;                                       /* never going to be taken */
    s_batch_n = 0;
    return 0;
}

/* Returns false when the target couldn't take the queue (no answer, 5xx or
 * 429), which stretches the next capture window. */
static bool upload(void)
{
    if (!s_ingest[0]) {
        size_t l;
        void *it;
        while ((it = capture_take(&l))) {
            capture_return(it, l);
            s_discarded++;
        }
        return true;
    }
    /* Send what was waiting when the pass began, and no more. Board A keeps
     * capturing while it uploads, so chasing new arrivals turned one pass into
     * a string of tiny POSTs (3-4 a second, 2026-11-05), each one extra work for
     * the server. Later arrivals wait for the next pass. */
    int left = capture_queued();
    int64_t deadline = esp_timer_get_time() + (int64_t)UPLOAD_MS * 1000;
    while (esp_timer_get_time() < deadline) {
        if (!s_batch_n) {
            if (left <= 0 || !build_batch(left)) break;
            left -= s_batch_n;
        }
        if (send_batch()) break;
    }
    int st = s_last_ingest_status;
    return !(s_batch_n && (st < 0 || st >= 500 || st == 429));
}

/* ---- Heartbeat ----------------------------------------------------------- */

/* "LEDs off" from My Nodes arrives in the heartbeat reply. Obey it only when
 * the server's value CHANGES, so a button press on the board isn't undone by
 * the next heartbeat. The last value seen is kept across reboots; a board that
 * has never seen one assumes "on", the server's default. */
static void apply_server_led(const char *resp)
{
    int v = json_get_bool(resp, "led_enabled");
    if (v < 0) return;
    uint8_t last = 1;
    nvs_handle_t h;
    if (nvs_open("da", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_get_u8(h, "ledsrv", &last);
    if (last != (uint8_t)v) {
        nvs_set_u8(h, "ledsrv", v);
        nvs_commit(h);
        led_set_enabled(v, false);
        if (s_link.role == LINK_A) link_send_led(v);
    }
    nvs_close(h);
}

static void send_heartbeats(void)
{
    capture_stats_t cs;
    capture_stats(&cs);
    bool ble_live = cs.ble_adv > s_hb_prev.ble_adv;
    bool wifi_live = cs.mgmt > s_hb_prev.mgmt;
    s_hb_prev = cs;

    /* On a two-board node Wi-Fi capture is the partner's: it is OK only
     * while the partner keeps reporting, and live while its frame count moves. */
    bool linked = s_link.role == LINK_A;
    bool wifi_ok = true;
    const char *wifi_fault = NULL;
    char model[80], partner[96] = "";
    strlcpy(model, g_model, sizeof model);
    if (linked) {
        link_status_t ps;
        int64_t age;
        bool heard = link_partner(&ps, &age);
        wifi_ok = heard && link_partner_alive();
        wifi_live = wifi_ok && ps.mgmt > s_partner_mgmt_prev;
        if (heard) s_partner_mgmt_prev = ps.mgmt;
        if (!wifi_ok) wifi_fault = heard ? "partner board stopped responding" : "partner board not connected";
        /* What board B runs, so the server can see an update reached both. */
        if (heard) snprintf(partner, sizeof partner, ",\"partner_fw_version\":\"%.24s\",\"partner_build\":\"%.8s\"",
                            ps.fw, ps.build);
        else strlcpy(partner, ",\"partner_fw_version\":null,\"partner_build\":null", sizeof partner);
        strlcat(model, " x2", sizeof model);
    }

    char temp[16] = "null";
    float t;
    if (s_tsens && temperature_sensor_get_celsius(s_tsens, &t) == ESP_OK) snprintf(temp, sizeof temp, "%.1f", t);
    wifi_ap_record_t ap;
    bool have_ap = esp_wifi_sta_get_ap_info(&ap) == ESP_OK;
    int64_t now = esp_timer_get_time();
    int offair = s_capture_start_us ? (int)(s_offair_us * 100 / (now - s_capture_start_us)) : 0;

    char common[900];
    snprintf(common, sizeof common,
             "\"node_id\":\"%s\",\"uptime_s\":%lld,\"fw_version\":\"%s\",\"cpu_count\":1,"
             "\"cpu_temp_c\":%s,\"os_codename\":\"esp-idf\",\"os_version\":\"%s\","
             "\"kernel\":null,\"bluez_version\":null,\"pi_model\":\"%s\",\"clock_source\":null,"
             "\"platform\":\"esp32c5\",\"board_mac\":\"%s\",\"free_heap\":%lu,"
             "\"uplink_rssi\":%d,\"uplink_channel\":%d,\"capture_events\":%lu,"
             "\"capture_dropped\":%lu,\"upload_sent\":%lu,\"upload_target\":\"%s\",\"offair_pct\":%d,"
             "\"buffered\":%d,\"dropped_total\":%lu,\"sent_total\":%lu,\"led_enabled\":%s,"
             "\"fw_update\":\"%s\"",
             g_node_id, (long long)(now / 1000000), FW_VERSION, temp, esp_get_idf_version(), model,
             g_mac, (unsigned long)esp_get_free_heap_size(), have_ap ? ap.rssi : 0,
             have_ap ? ap.primary : 0, (unsigned long)cs.events, (unsigned long)cs.dropped,
             (unsigned long)s_sent, ingest_prod() ? "production" : s_ingest[0] ? "local-test" : "off", offair,
             /* The Pi's own counters, which the server stores and shows in admin. */
             capture_queued() + s_batch_n,
             (unsigned long)(cs.dropped + s_rejected + s_discarded), (unsigned long)s_sent,
             led_enabled() ? "true" : "false", fwupdate_state());

    /* One heartbeat for the whole board. The Pi sends one per feeder because
     * BLE, 2.4 and 5 GHz are separate programs there; here one radio does all
     * three, and every extra POST is time off the air. No "feeder" field (the
     * pre-v1.5.0 single-heartbeat shape); "platform" tells the server it's a
     * C5, which reports BLE and Wi-Fi together. */
    char body[1500], resp[200], fault[140] = "";
    bool ble_ok = capture_ble_ready();
    led_note_ble(ble_ok);
    if (wifi_fault) snprintf(fault, sizeof fault, ",\"wifi_fault\":\"%s\"", wifi_fault);
    if (!ble_ok) strlcat(fault, ",\"ble_fault\":\"BLE controller not started\"", sizeof fault);
    /* "sweep" when Wi-Fi has a radio to itself (the partner), "dwell" when
     * it shares one with BLE and the uplink. */
    snprintf(body, sizeof body,
             "{%s,\"ble_ok\":%s,\"ble_adapter\":\"esp32c5\",\"ble_scanning\":%s,"
             "\"wifi_ok\":%s,\"wifi_adapter\":\"esp32c5\",\"scanning\":%s,\"scan_mode\":\"%s\"%s%s}",
             common, ble_ok ? "true" : "false", ble_live ? "true" : "false", wifi_ok ? "true" : "false",
             wifi_live ? "true" : "false", linked ? "sweep" : "dwell", fault, partner);
    int64_t t0 = esp_timer_get_time();
    int st = api_post("/node/heartbeat", body, s_cfg.cred, resp, sizeof resp, false);
    s_last_hb_status = st;
    led_note_server(st > 0);
    if (st >= 200 && st < 300) {
        apply_server_led(resp);
        fwupdate_server_ok();                 /* new firmware on trial: it works, keep it */
        /* The owner's My Nodes setting; a reply without it means off. */
        fwupdate_set_auto(json_get_bool(resp, "auto_update") == 1);
        if (fwupdate_auto() && json_get_bool(resp, "firmware_check") == 1) fwupdate_check_soon();
    }
    if (st < 200 || st >= 300) ESP_LOGW(TAG, "heartbeat -> %d %.120s", st, resp);
    else ESP_LOGI(TAG, "heartbeat -> %d in %lld ms", st, (esp_timer_get_time() - t0) / 1000);
    s_last_hb_us = esp_timer_get_time();
}

/* After a real power-up (someone just plugged the board in, maybe somewhere
 * new), a saved network that still can't be joined after 3 minutes opens the
 * Wi-Fi change setup network. Only in the first 10 minutes and never after a
 * software restart, so a node that loses its network mid-week doesn't keep
 * putting an open setup network on the air: its owner power-cycles it. */
#define FALLBACK_AFTER_US  (3LL * 60 * 1000000)
#define FALLBACK_UNTIL_US  (10LL * 60 * 1000000)

static void maybe_open_wifi_setup(void)
{
    int64_t up = esp_timer_get_time();
    if (boot_was_power_on() && up >= FALLBACK_AFTER_US && up < FALLBACK_UNTIL_US)
        request_wifi_setup("couldn't join the saved network after power-up", true);
}

/* ---- Run loop ------------------------------------------------------------ */

static void uplink_task(void *arg)
{
    while (!link_up()) {
        maybe_open_wifi_setup();
        ESP_LOGW(TAG, "can't join any saved Wi-Fi network; retrying in 30 s");
        vTaskDelay(pdMS_TO_TICKS(30000));
    }
    ESP_LOGI(TAG, "online; heartbeat, then capture");
    send_heartbeats();
    s_capture_start_us = esp_timer_get_time();

    for (;;) {
        link_down();
        capture_run();
        /* While uploads keep failing, capture for longer between tries
         * (30, 60, 120, 240 s) and don't let a full ring force another
         * attempt: the ring drops its oldest events instead. Otherwise an
         * unreachable server keeps the board off the air retrying. */
        int64_t window = (int64_t)CAPTURE_MS << (s_fail_streak > 3 ? 3 : s_fail_streak);
        int64_t t0 = esp_timer_get_time();
        for (;;) {
            vTaskDelay(pdMS_TO_TICKS(500));
            int64_t ms = (esp_timer_get_time() - t0) / 1000;
            if (!s_fail_streak && capture_fill_pct() >= FLUSH_PCT) break;
            if (ms >= window + (MAX_DEFER_MS - CAPTURE_MS)) break;
            if (ms >= window && !capture_camping()) break;
        }

        int64_t off0 = esp_timer_get_time();
        capture_pause();
        bool up = link_up();
        int64_t joined = esp_timer_get_time();
        if (up) {
            ESP_LOGI(TAG, "rejoined in %lld ms", (joined - off0) / 1000);
            bool ok = upload();
            s_fail_streak = ok ? 0 : s_fail_streak + 1;
            ESP_LOGI(TAG, "upload took %lld ms", (esp_timer_get_time() - joined) / 1000);
            if (s_force_hb || esp_timer_get_time() - s_last_hb_us >= (HEARTBEAT_MS - 5000) * 1000LL) {
                s_force_hb = false;
                send_heartbeats();
            }
            if (fwupdate_due()) fwupdate_run();      /* restarts if it installs one */
        } else {
            s_connect_fails++;
            s_fail_streak++;
        }
        s_last_phase_us = esp_timer_get_time() - off0;
        s_offair_us += s_last_phase_us;
        s_phases++;
        fwupdate_tick();
        ESP_LOGI(TAG, "upload phase %.1f s: sent %lu total, ring %d%%, ingest %d%s",
                 s_last_phase_us / 1e6, (unsigned long)s_sent, capture_fill_pct(), s_last_ingest_status,
                 s_fail_streak ? ", backing off" : "");
    }
}

/* Board A of a two-board node: join once and stay. BLE runs alongside the
 * connection, the partner's Wi-Fi captures arrive over the link into the
 * same ring, and nothing ever has to leave the air to upload. */
#define BETTER_CHECK_US  (15LL * 60 * 1000000)   /* board A: look for a preferred network */

static void uplink_linked_task(void *arg)
{
    while (!link_up()) {
        maybe_open_wifi_setup();
        ESP_LOGW(TAG, "can't join any saved Wi-Fi network; retrying in 30 s");
        vTaskDelay(pdMS_TO_TICKS(30000));
    }
    ESP_LOGI(TAG, "online as board A: staying connected, BLE here, Wi-Fi on the partner");
    capture_run();
    send_heartbeats();
    s_capture_start_us = esp_timer_get_time();
    vTaskDelay(pdMS_TO_TICKS(esp_random() % LINKED_UPLOAD_MS));   /* so boards don't fall into step */
    int64_t next_better_check = esp_timer_get_time() + BETTER_CHECK_US;
    for (;;) {
        /* Back home with the hotspot still on: move to the network preferred. */
        if (esp_timer_get_time() >= next_better_check) {
            next_better_check = esp_timer_get_time() + BETTER_CHECK_US;
            if (better_network_in_range()) {
                ESP_LOGI(TAG, "a preferred saved network is in range; moving off the %s network",
                         SLOT_NAME[s_cur_slot]);
                link_down();
                s_ap_known = false;
                if (!link_up()) {
                    s_connect_fails++;
                    s_fail_streak++;
                }
            }
        }
        /* One failure is usually a blip, and a retry carries the same
         * Idempotency-Key, so it's safe: wait longer only from the third
         * failure in a row (10, 20, 40, 80 s). */
        int over = s_fail_streak > 2 ? s_fail_streak - 2 : 0;
        int64_t wait_us = (int64_t)LINKED_UPLOAD_MS * 1000 << (over > 4 ? 4 : over);
        int64_t t0 = esp_timer_get_time();
        while (esp_timer_get_time() - t0 < wait_us) {
            vTaskDelay(pdMS_TO_TICKS(250));
            if (!s_fail_streak && capture_queued() >= LINKED_EARLY_EVENTS) break;
        }
        if (!(xEventGroupGetBits(s_net) & NET_UP)) {
            ESP_LOGW(TAG, "connection lost; rejoining");
            if (!link_up()) {
                s_connect_fails++;
                s_fail_streak++;
                continue;
            }
        }
        bool ok = upload();
        s_fail_streak = ok ? 0 : s_fail_streak + 1;
        if (s_force_hb || esp_timer_get_time() - s_last_hb_us >= HEARTBEAT_MS * 1000LL) {
            s_force_hb = false;
            send_heartbeats();
        }
        fwupdate_tick();
        /* Not while board B is being updated: both need the memory, and B's
         * update would be cut off by this board restarting. */
        if (fwupdate_due() && !link_ota_busy()) fwupdate_run();   /* restarts if it installs one */
    }
}

/* ---- Control ------------------------------------------------------------- */

bool uplink_set_ingest(const char *arg)
{
    nvs_handle_t h;
    if (!strcmp(arg, "off")) {
        s_ingest[0] = 0;
    } else if (!strcmp(arg, "prod")) {
        /* Production /ingest, through api_base() with the usual failover. */
        strlcpy(s_ingest, "prod", sizeof s_ingest);
    } else if (!strncmp(arg, "http://", 7) && strlen(arg) < sizeof s_ingest) {
        /* A test receiver of your own, for development. */
        strlcpy(s_ingest, arg, sizeof s_ingest);
        size_t l = strlen(s_ingest);
        if (l && s_ingest[l - 1] == '/') s_ingest[l - 1] = 0;
    } else {
        return false;
    }
    if (nvs_open("da", NVS_READWRITE, &h) == ESP_OK) {
        /* "off" is saved as a word: a missing key means production. */
        nvs_set_str(h, "ingest", s_ingest[0] ? s_ingest : "off");
        nvs_commit(h);
        nvs_close(h);
    }
    return true;
}

void uplink_force_heartbeat(void) { s_force_hb = true; }

bool uplink_set_band(const char *arg)
{
    if (!strcmp(arg, "auto")) s_uplink_band = UPLINK_AUTO;
    else if (!strcmp(arg, "5g")) s_uplink_band = UPLINK_5G;
    else if (!strcmp(arg, "2g")) s_uplink_band = UPLINK_2G;
    else return false;
    s_ap_known = false;          /* choose an access point again under the new rule */
    nvs_handle_t h;
    if (nvs_open("da", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "upband", s_uplink_band);
        nvs_commit(h);
        nvs_close(h);
    }
    return true;
}

void uplink_print_status(void)
{
    capture_stats_t cs;
    capture_stats(&cs);
    int64_t now = esp_timer_get_time();
    if (s_cur_slot >= 0)
        printf("wifi     %s \"%s\", %s\n", SLOT_NAME[s_cur_slot], s_cfg.net[s_cur_slot].ssid,
               (xEventGroupGetBits(s_net) & NET_UP) ? "connected (upload phase)" : "off-network (capturing)");
    else
        printf("wifi     not joined yet\n");
    printf("saved   ");
    for (int i = 0; i < WIFI_SLOTS; i++)
        printf(" %s %s%s%s%s", SLOT_NAME[i], s_cfg.net[i].ssid[0] ? "\"" : "", s_cfg.net[i].ssid[0] ? s_cfg.net[i].ssid : "(none)",
               s_cfg.net[i].ssid[0] ? "\"" : "", i < WIFI_SLOTS - 1 ? "," : "\n");
    printf("capture  %lu events, %lu dropped (ring full), %lu unrecognised BLE, %lu camps, ring %d%%%s\n",
           (unsigned long)cs.events, (unsigned long)cs.dropped, (unsigned long)cs.unrecognised,
           (unsigned long)cs.camps, capture_fill_pct(), capture_camping() ? ", CAMPING" : "");
    printf("upload   target %s, sent %lu, refused %lu, discarded %lu, pending %d, last HTTP %d\n",
           ingest_prod() ? "PRODUCTION (/ingest)" : s_ingest[0] ? s_ingest : "OFF",
           (unsigned long)s_sent, (unsigned long)s_rejected,
           (unsigned long)s_discarded, s_batch_n, s_last_ingest_status);
    if (s_capture_start_us)
        printf("off-air  %.1f%% over %lu phases, last %.1f s, %lu failed joins\n",
               s_offair_us * 100.0 / (now - s_capture_start_us), (unsigned long)s_phases,
               s_last_phase_us / 1e6, (unsigned long)s_connect_fails);
    printf("api      %s, heartbeat last HTTP %d, %lld s ago\n", api_base(), s_last_hb_status,
           s_last_hb_us ? (long long)((now - s_last_hb_us) / 1000000) : -1LL);
    printf("uplink   band %s, %lu drops during uploads\n", BAND_NAME[s_uplink_band],
           (unsigned long)s_phase_drops);
    printf("update   %s\n", fwupdate_state());
    printf("boot_id  %s, heap free %lu, internal %lu, largest block %lu, lowest ever %lu\n", s_boot_id,
           (unsigned long)esp_get_free_heap_size(),
           (unsigned long)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
           (unsigned long)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
           (unsigned long)esp_get_minimum_free_heap_size());
    link_print_status();
}

void uplink_start(const node_cfg_t *cfg, const link_cfg_t *link)
{
    s_cfg = *cfg;
    s_link = *link;
    s_net = xEventGroupCreate();
    /* Taken once, before Wi-Fi and TLS split the heap up. Only a firmware
     * download that is short of memory gives it up for a while. */
    s_batch = malloc(BATCH_HEAD + BATCH_BYTES);
    if (!s_batch) ESP_LOGE(TAG, "no memory for the upload buffer; events can't be sent");
    snprintf(s_boot_id, sizeof s_boot_id, "%08lx%08lx", (unsigned long)esp_random(), (unsigned long)esp_random());

    strlcpy(s_ingest, "prod", sizeof s_ingest);    /* also when NVS can't be opened */
    nvs_handle_t h;
    if (nvs_open("da", NVS_READONLY, &h) == ESP_OK) {
        size_t l = sizeof s_ingest;
        if (nvs_get_str(h, "ingest", s_ingest, &l) != ESP_OK) strlcpy(s_ingest, "prod", sizeof s_ingest);
        else if (!strcmp(s_ingest, "off")) s_ingest[0] = 0;     /* turned off on purpose */
        uint8_t v = 0;
        if (nvs_get_u8(h, "upband", &v) == ESP_OK && v <= UPLINK_2G) s_uplink_band = v;
        nvs_close(h);
    }

    temperature_sensor_config_t tc = TEMPERATURE_SENSOR_CONFIG_DEFAULT(-10, 80);
    if (temperature_sensor_install(&tc, &s_tsens) == ESP_OK) temperature_sensor_enable(s_tsens);
    else s_tsens = NULL;

    s_sta = esp_netif_create_default_wifi_sta();
    esp_netif_set_hostname(s_sta, g_node_id);
    wifi_init_config_t wc = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&wc));
    esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, on_net_event, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_net_event, NULL);
    esp_wifi_set_storage(WIFI_STORAGE_RAM);
    esp_wifi_set_mode(WIFI_MODE_STA);
    ESP_ERROR_CHECK(esp_wifi_start());
#if SOC_WIFI_SUPPORT_5G
    esp_wifi_set_band_mode(WIFI_BAND_MODE_AUTO);
#endif
    if (s_link.role == LINK_A) capture_set_mode(CAPTURE_BLE_ONLY);
    capture_init();
    if (s_link.role == LINK_A) link_a_start(&s_link);
    fwupdate_init();
    ESP_LOGI(TAG, "boot_id %s, ingest %s, uplink band %s", s_boot_id,
             s_ingest[0] ? s_ingest : "OFF", BAND_NAME[s_uplink_band]);
    xTaskCreate(s_link.role == LINK_A ? uplink_linked_task : uplink_task, "uplink", 8192, NULL, 5, NULL);
}
