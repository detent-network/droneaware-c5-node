/*
 * Setup mode: an open "DroneAware-Setup-XXXX" network with a captive portal.
 *
 * The phone joins, the portal asks for a Wi-Fi network (saved as home,
 * mobile hotspot or work) and an enrollment token, and the board then joins that Wi-Fi and enrolls while the setup
 * network stays up (AP+STA), so the page can report a wrong password, a
 * rejected token or a taken name instead of just vanishing. When the board
 * joins a network on another channel the setup network follows it, and the
 * phone drops and rejoins; the page keeps polling through that.
 *
 * The password and token are never logged.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"

#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "lwip/inet.h"
#include "soc/soc_caps.h"

#include "dns_server.h"   /* needs esp_netif.h first */
#include "node.h"

extern const char portal_html_start[] asm("_binary_portal_html_start");
extern const char portal_html_end[]   asm("_binary_portal_html_end");
extern const char agreement_start[]   asm("_binary_agreement_txt_start");
extern const char agreement_end[]     asm("_binary_agreement_txt_end");

enum { ST_IDLE, ST_JOINING, ST_WIFI_FAILED, ST_ENROLLING, ST_ENROLL_FAILED, ST_DONE };
static const char *ST_NAME[] = { "idle", "joining", "wifi_failed", "enrolling", "enroll_failed", "done" };

#define GOT_IP   BIT0
#define STA_FAIL BIT1

static EventGroupHandle_t s_ev;

/* The setup network's own address. Not ESP-IDF's default 192.168.4.1: eero
 * routers, among others, give their own networks 192.168.4.x, and then the
 * board can't tell its router (and DNS server) from itself. Its lookups were
 * answered by its own setup DNS server and its connections refused by itself,
 * so enrollment failed on such networks (2026-11-15). This range is one home
 * and phone networks don't use. A bench build can override it. */
#ifndef SETUP_AP_IP
#define SETUP_AP_IP   "10.217.83.1"
#endif
#define SETUP_AP_MASK "255.255.255.0"
static esp_netif_t *s_ap_netif, *s_sta_netif;
static int s_join_rssi;
static volatile int s_state = ST_IDLE;
static volatile int s_fail_reason;
static char s_msg[320];
static char s_scan[2048] = "[]";
static wifi_net_t s_try;             /* the network being tried */
static int s_try_slot = SLOT_HOME;   /* where it is saved if it works */
static char s_token[512];
static TaskHandle_t s_worker;

/* Wi-Fi change mode: the board is already enrolled and only needs a new
 * network (a changed password, a renamed network, a new location). The
 * credential is kept, so no token and no agreement. The setup network closes
 * after 15 minutes unused, and the saved network is retried meanwhile in
 * case it was only down. */
static bool s_change_only;
static bool s_retry_old;
static node_cfg_t s_existing;
static volatile bool s_retrying;
#define CHANGE_WINDOW_US  (15LL * 60 * 1000000)
#define RETRY_OLD_EVERY   pdMS_TO_TICKS(60000)

static void set_state(int st, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(s_msg, sizeof s_msg, fmt, ap);
    va_end(ap);
    s_state = st;
    ESP_LOGI(TAG, "setup: %s: %s", ST_NAME[st], s_msg);
}

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        s_fail_reason = ((wifi_event_sta_disconnected_t *)data)->reason;
        xEventGroupSetBits(s_ev, STA_FAIL);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STACONNECTED) {
        ESP_LOGI(TAG, "a device joined the setup network");
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        xEventGroupSetBits(s_ev, GOT_IP);
    }
}

/* ---- Network scan -------------------------------------------------------- */

static int by_rssi(const void *a, const void *b)
{
    return ((const wifi_ap_record_t *)b)->rssi - ((const wifi_ap_record_t *)a)->rssi;
}

static void do_scan(void)
{
    wifi_scan_config_t sc = { .show_hidden = false };
    if (esp_wifi_scan_start(&sc, true) != ESP_OK) return;
    uint16_t n = 30;
    wifi_ap_record_t *recs = calloc(n, sizeof *recs);
    if (!recs) return;
    esp_wifi_scan_get_ap_records(&n, recs);
    qsort(recs, n, sizeof *recs, by_rssi);

    size_t o = 0;
    o += snprintf(s_scan + o, sizeof s_scan - o, "[");
    int listed = 0;
    for (int i = 0; i < n; i++) {
        const char *ssid = (const char *)recs[i].ssid;
        if (!ssid[0]) continue;
        bool dup = false;
        for (int j = 0; j < i && !dup; j++) dup = !strcmp(ssid, (const char *)recs[j].ssid);
        if (dup) continue;
        char esc[100];
        json_escape(esc, sizeof esc, ssid);
        int w = snprintf(s_scan + o, sizeof s_scan - o,
                         "%s{\"ssid\":\"%s\",\"rssi\":%d,\"band\":%d,\"secure\":%s}",
                         listed ? "," : "", esc, recs[i].rssi, recs[i].primary > 14 ? 5 : 2,
                         recs[i].authmode == WIFI_AUTH_OPEN ? "false" : "true");
        if (w < 0 || o + w >= sizeof s_scan - 2) break;
        o += w;
        listed++;
    }
    snprintf(s_scan + o, sizeof s_scan - o, "]");
    free(recs);
    ESP_LOGI(TAG, "scan: %d networks", listed);
}

/* ---- Join + enroll worker ------------------------------------------------ */

static const char *reason_text(int r)
{
    switch (r) {
    case WIFI_REASON_NO_AP_FOUND:
    case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
    case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
        return "the network wasn't found. Is it in range?";
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_AUTH_EXPIRE:
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_MIC_FAILURE:
        return "the password was rejected";
    default:
        return NULL;
    }
}

static bool join(void)
{
    wifi_config_t w = { 0 };
    strlcpy((char *)w.sta.ssid, s_try.ssid, sizeof w.sta.ssid);
    strlcpy((char *)w.sta.password, s_try.pass, sizeof w.sta.password);
    esp_wifi_disconnect();
    vTaskDelay(pdMS_TO_TICKS(300));      /* let a stale disconnect event pass */
    esp_wifi_set_config(WIFI_IF_STA, &w);

    int reason = -1;
    for (int attempt = 0; attempt < 3; attempt++) {
        xEventGroupClearBits(s_ev, GOT_IP | STA_FAIL);
        esp_wifi_connect();
        EventBits_t b = xEventGroupWaitBits(s_ev, GOT_IP | STA_FAIL, pdTRUE, pdFALSE,
                                            pdMS_TO_TICKS(20000));
        if (b & GOT_IP) return true;
        reason = (b & STA_FAIL) ? s_fail_reason : -1;
        if (reason_text(reason)) break;  /* retrying won't change a definite answer */
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    esp_wifi_disconnect();
    const char *why = reason_text(reason);
    if (why)
        set_state(ST_WIFI_FAILED, "Couldn't join \"%s\": %s.", s_try.ssid, why);
    else
        set_state(ST_WIFI_FAILED, "Couldn't join \"%s\" (no answer, reason %d). Check the password and try again.",
                  s_try.ssid, reason);
    return false;
}

static bool in_setup_net(uint32_t addr, const esp_netif_ip_info_t *ap)
{
    return addr && (addr & ap->netmask.addr) == (ap->ip.addr & ap->netmask.addr);
}

/* Log what the network gave the board, and refuse to enroll through a network
 * whose addresses overlap the setup network's: every request would come back
 * to the board itself (see SETUP_AP_IP). Returns true when it's safe. */
static bool joined_network_ok(void)
{
    esp_netif_ip_info_t s = { 0 }, a = { 0 };
    esp_netif_dns_info_t d[2] = { 0 };
    esp_netif_get_ip_info(s_sta_netif, &s);
    esp_netif_get_ip_info(s_ap_netif, &a);
    esp_netif_get_dns_info(s_sta_netif, ESP_NETIF_DNS_MAIN, &d[0]);
    esp_netif_get_dns_info(s_sta_netif, ESP_NETIF_DNS_BACKUP, &d[1]);
    uint32_t dns[2];
    for (int i = 0; i < 2; i++)
        dns[i] = d[i].ip.type == ESP_IPADDR_TYPE_V4 ? d[i].ip.u_addr.ip4.addr : 0;
    wifi_ap_record_t r = { 0 };
    s_join_rssi = esp_wifi_sta_get_ap_info(&r) == ESP_OK ? r.rssi : 0;
    esp_ip4_addr_t d0 = { .addr = dns[0] }, d1 = { .addr = dns[1] };
    ESP_LOGI(TAG, "joined \"%s\": address " IPSTR "/%d, gateway " IPSTR ", DNS " IPSTR " " IPSTR
             ", signal %d dBm, channel %d", s_try.ssid, IP2STR(&s.ip), __builtin_popcount(s.netmask.addr),
             IP2STR(&s.gw), IP2STR(&d0), IP2STR(&d1), s_join_rssi, r.primary);

    uint32_t both = a.netmask.addr & s.netmask.addr;
    bool clash = (s.ip.addr & both) == (a.ip.addr & both) || in_setup_net(s.gw.addr, &a) ||
                 in_setup_net(dns[0], &a) || in_setup_net(dns[1], &a);
    if (!clash) return true;
    ESP_LOGE(TAG, "\"%s\" overlaps the setup network " IPSTR "/%d; not enrolling through it",
             s_try.ssid, IP2STR(&a.ip), __builtin_popcount(a.netmask.addr));
    set_state(ST_ENROLL_FAILED, "Joined \"%s\", but it uses the same addresses (" IPSTR ") as this "
              "board's setup network, so the board can't reach the internet through it. Please try "
              "another network, and tell DroneAware support which router you have.",
              s_try.ssid, IP2STR(&s.gw));
    return false;
}

static void enroll(void)
{
    set_state(ST_ENROLLING, "Connected to \"%s\". Enrolling with DroneAware...", s_try.ssid);

    char tok[600], body[800], resp[768];
    json_escape(tok, sizeof tok, s_token);
    /* Same body install.sh sends. No coordinates: the location is set in
     * My Nodes, since a captive portal page can't use the phone's GPS. */
    snprintf(body, sizeof body,
             "{\"node_id\":\"%s\",\"enrollment_token\":\"%s\",\"mobile\":false,"
             "\"has_gps\":false,\"lat\":null,\"lon\":null,\"agreement_version\":\"%s\"}",
             g_node_id, tok, AGREEMENT_VERSION);
    memset(tok, 0, sizeof tok);
    int st = api_post("/node/enroll", body, NULL, resp, sizeof resp, true);
    memset(body, 0, sizeof body);

    /* A reply that isn't JSON came from something in front of the API (a
     * Cloudflare challenge page, a captive login on the home network), not
     * from DroneAware itself. */
    const char *p = resp;
    while (*p == ' ' || *p == '\r' || *p == '\n' || *p == '\t') p++;
    if (st > 0 && *p != '{') {
        set_state(ST_ENROLL_FAILED, "The request was blocked by network protection (HTTP %d) before "
                  "it reached DroneAware. Please contact DroneAware support.", st);
        return;
    }

    if (st == 200 || st == 201) {
        static node_cfg_t c;
        memset(&c, 0, sizeof c);
        c.net[s_try_slot] = s_try;
        if (!json_get_str(resp, "node_credential", c.cred, sizeof c.cred) || !c.cred[0]) {
            set_state(ST_ENROLL_FAILED, "DroneAware answered (HTTP %d) but sent no credential: %.120s", st, resp);
            return;
        }
        esp_err_t saved = cfg_save(&c);
        memset(&c, 0, sizeof c);
        if (saved != ESP_OK) {
            set_state(ST_ENROLL_FAILED, "Enrolled, but the board couldn't save its settings. Try again.");
            return;
        }
        char how[16] = "";
        json_get_str(resp, "status", how, sizeof how);
        if (!strcmp(how, "existing"))
            set_state(ST_DONE, "Reconnected to your existing node %s. Its name, location and history "
                      "are kept. The board is restarting and the setup network will close.", g_node_id);
        else
            set_state(ST_DONE, "Enrolled as %s. You can rename it and set its location in My Nodes. "
                      "The board is restarting and the setup network will close.", g_node_id);
        vTaskDelay(pdMS_TO_TICKS(15000));   /* give the phone time to show it */
        esp_restart();
    } else if (st == 403) {
        set_state(ST_ENROLL_FAILED, "The token wasn't accepted. Tokens expire after 15 minutes and work "
                  "once. Get a new one from My Nodes > Add Node and try again.");
    } else if (st == 409) {
        set_state(ST_ENROLL_FAILED, "This board is registered to a different DroneAware account. "
                  "Remove it in My Nodes on that account, or contact support.");
    } else if (st == 422) {
        set_state(ST_ENROLL_FAILED, "DroneAware couldn't read the board's request (HTTP 422). "
                  "This is a firmware problem; please report it.");
    } else if (st < 0) {
        set_state(ST_ENROLL_FAILED, "Joined \"%s\" (signal %d dBm) but couldn't reach DroneAware. "
                  "droneaware.io: %s. detent.network: %s. Does this network have internet access?",
                  s_try.ssid, s_join_rssi, api_failure(0), api_failure(1));
    } else {
        set_state(ST_ENROLL_FAILED, "DroneAware didn't accept the enrollment (HTTP %d): %.160s", st, resp);
    }
}

static void change_wifi(void)
{
    static const char *const LABEL[WIFI_SLOTS] = { "home", "mobile hotspot", "work" };
    node_cfg_t c = s_existing;
    c.net[s_try_slot] = s_try;
    if (cfg_save(&c) != ESP_OK) {
        set_state(ST_WIFI_FAILED, "Joined \"%s\", but the board couldn't save it. Try again.", s_try.ssid);
        return;
    }
    s_existing = c;
    set_state(ST_DONE, "Connected to \"%s\" and saved it as the %s network. Node %s keeps its DroneAware "
              "enrollment. The board is restarting and the setup network will close.",
              s_try.ssid, LABEL[s_try_slot], g_node_id);
    vTaskDelay(pdMS_TO_TICKS(10000));
    esp_restart();
}

static void worker_task(void *arg)
{
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        if (join()) {
            if (s_change_only) change_wifi();
            else if (joined_network_ok()) enroll();
        }
        memset(s_token, 0, sizeof s_token);
    }
}

/* Wi-Fi change mode only: close the setup network after its window, and
 * go back to normal operation if the saved network turns out to be fine. */
static void change_watch_task(void *arg)
{
    int64_t start = esp_timer_get_time();
    for (;;) {
        vTaskDelay(RETRY_OLD_EVERY);
        bool idle = s_state == ST_IDLE || s_state == ST_WIFI_FAILED;
        if (!idle) continue;
        if (esp_timer_get_time() - start >= CHANGE_WINDOW_US) {
            ESP_LOGI(TAG, "Wi-Fi change window closed unused; back to normal operation");
            esp_restart();
        }
        if (!s_retry_old) continue;     /* opened on purpose: leave it to the owner */
        s_retrying = true;
        for (int k = 0; k < WIFI_SLOTS; k++) {
            const wifi_net_t *n = &s_existing.net[SLOT_ORDER[k]];
            if (!n->ssid[0]) continue;
            wifi_config_t w = { 0 };
            strlcpy((char *)w.sta.ssid, n->ssid, sizeof w.sta.ssid);
            strlcpy((char *)w.sta.password, n->pass, sizeof w.sta.password);
            esp_wifi_set_config(WIFI_IF_STA, &w);
            xEventGroupClearBits(s_ev, GOT_IP | STA_FAIL);
            esp_wifi_connect();
            EventBits_t b = xEventGroupWaitBits(s_ev, GOT_IP | STA_FAIL, pdTRUE, pdFALSE, pdMS_TO_TICKS(15000));
            if (b & GOT_IP) {
                ESP_LOGI(TAG, "saved network \"%s\" is reachable again; back to normal operation", n->ssid);
                esp_restart();
            }
            esp_wifi_disconnect();
        }
        s_retrying = false;
    }
}

/* ---- HTTP ---------------------------------------------------------------- */

static void url_decode(char *dst, size_t n, const char *src)
{
    size_t o = 0;
    for (; *src && o + 1 < n; src++) {
        if (*src == '+') {
            dst[o++] = ' ';
        } else if (*src == '%' && src[1] && src[2]) {
            char hex[3] = { src[1], src[2], 0 };
            dst[o++] = (char)strtol(hex, NULL, 16);
            src += 2;
        } else {
            dst[o++] = *src;
        }
    }
    dst[o] = 0;
}

static void trim(char *s)
{
    char *p = s;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    memmove(s, p, strlen(p) + 1);
    size_t l = strlen(s);
    while (l && (s[l - 1] == ' ' || s[l - 1] == '\t' || s[l - 1] == '\r' || s[l - 1] == '\n')) s[--l] = 0;
}

static esp_err_t send_json(httpd_req_t *r, const char *json)
{
    httpd_resp_set_type(r, "application/json");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    return httpd_resp_sendstr(r, json);
}

static esp_err_t h_root(httpd_req_t *r)
{
    httpd_resp_set_type(r, "text/html");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    return httpd_resp_send(r, portal_html_start, portal_html_end - portal_html_start - 1);
}

static esp_err_t h_agreement(httpd_req_t *r)
{
    httpd_resp_set_type(r, "text/plain; charset=utf-8");
    return httpd_resp_send(r, agreement_start, agreement_end - agreement_start - 1);
}

static esp_err_t h_scan(httpd_req_t *r)
{
    char q[32];
    if (httpd_req_get_url_query_str(r, q, sizeof q) == ESP_OK && strstr(q, "refresh=1") &&
        s_state != ST_JOINING && s_state != ST_ENROLLING)
        do_scan();
    /* Which networks are saved (names only, never passwords), so the page
     * can show what each slot holds and offer to forget one. */
    char saved[3 * 104 + 4] = "[";
    for (int i = 0; s_change_only && i < WIFI_SLOTS; i++) {
        char esc[100];
        json_escape(esc, sizeof esc, s_existing.net[i].ssid);
        strlcat(saved, i ? ",\"" : "\"", sizeof saved);
        strlcat(saved, esc, sizeof saved);
        strlcat(saved, "\"", sizeof saved);
    }
    strlcat(saved, "]", sizeof saved);
    char *out = malloc(sizeof s_scan + sizeof saved + 128);
    if (!out) return httpd_resp_send_500(r);
    snprintf(out, sizeof s_scan + sizeof saved + 128,
             "{\"node_id\":\"%s\",\"mode\":\"%s\",\"saved\":%s,\"networks\":%s}",
             g_node_id, s_change_only ? "wifi" : "enroll", saved, s_scan);
    esp_err_t err = send_json(r, out);
    free(out);
    return err;
}

static esp_err_t h_status(httpd_req_t *r)
{
    char esc[400], out[512];
    json_escape(esc, sizeof esc, s_msg);
    snprintf(out, sizeof out, "{\"state\":\"%s\",\"msg\":\"%s\",\"node_id\":\"%s\"}",
             ST_NAME[s_state], esc, g_node_id);
    return send_json(r, out);
}

static esp_err_t h_setup(httpd_req_t *r)
{
    if (s_state == ST_JOINING || s_state == ST_ENROLLING || s_state == ST_DONE)
        return send_json(r, "{\"ok\":false,\"msg\":\"Already working on it.\"}");
    if (s_retrying)
        return send_json(r, "{\"ok\":false,\"msg\":\"Checking the old network; try again in a few seconds.\"}");

    char body[1536], raw[640];
    int len = r->content_len;
    if (len <= 0 || len >= (int)sizeof body)
        return send_json(r, "{\"ok\":false,\"msg\":\"Request too large.\"}");
    for (int got = 0; got < len;) {
        int k = httpd_req_recv(r, body + got, len - got);
        if (k == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (k <= 0) return ESP_FAIL;
        got += k;
    }
    body[len] = 0;

    /* Same consent install.sh takes: the server records it with the
     * enrollment as the audit trail. */
    bool agreed = httpd_query_key_value(body, "agree", raw, sizeof raw) == ESP_OK && !strcmp(raw, "1");

    wifi_net_t c = { 0 };
    if (httpd_query_key_value(body, "ssid", raw, sizeof raw) == ESP_OK)
        url_decode(c.ssid, sizeof c.ssid, raw);
    if (httpd_query_key_value(body, "pass", raw, sizeof raw) == ESP_OK)
        url_decode(c.pass, sizeof c.pass, raw);
    int slot = SLOT_HOME;
    if (httpd_query_key_value(body, "slot", raw, sizeof raw) == ESP_OK) {
        slot = slot_from_name(raw);
        if (slot < 0) slot = SLOT_HOME;
    }
    s_token[0] = 0;
    if (httpd_query_key_value(body, "token", raw, sizeof raw) == ESP_OK)
        url_decode(s_token, sizeof s_token, raw);
    memset(body, 0, sizeof body);
    memset(raw, 0, sizeof raw);
    trim(s_token);

    if (!s_change_only && !agreed)
        return send_json(r, "{\"ok\":false,\"msg\":\"Please read and accept the Contributor Agreement.\"}");
    if (!c.ssid[0]) return send_json(r, "{\"ok\":false,\"msg\":\"Choose a Wi-Fi network.\"}");
    if (!s_change_only && !s_token[0])
        return send_json(r, "{\"ok\":false,\"msg\":\"Paste your DroneAware token.\"}");

    s_try = c;
    s_try_slot = slot;
    set_state(ST_JOINING, "Joining \"%s\"... Your phone may briefly drop off this setup network.", c.ssid);
    xTaskNotifyGive(s_worker);
    return send_json(r, "{\"ok\":true}");
}

/* Wi-Fi change mode: forget one saved network, but never the last one. */
static esp_err_t h_forget(httpd_req_t *r)
{
    char body[64], raw[16];
    int len = r->content_len;
    if (!s_change_only || s_state == ST_JOINING || s_state == ST_DONE || s_retrying)
        return send_json(r, "{\"ok\":false,\"msg\":\"Not now; try again in a few seconds.\"}");
    if (len <= 0 || len >= (int)sizeof body || httpd_req_recv(r, body, len) != len)
        return send_json(r, "{\"ok\":false,\"msg\":\"Bad request.\"}");
    body[len] = 0;
    int slot = httpd_query_key_value(body, "slot", raw, sizeof raw) == ESP_OK ? slot_from_name(raw) : -1;
    if (slot < 0 || !s_existing.net[slot].ssid[0])
        return send_json(r, "{\"ok\":false,\"msg\":\"Nothing saved there.\"}");
    if (cfg_saved_count(&s_existing) <= 1)
        return send_json(r, "{\"ok\":false,\"msg\":\"This is the only saved network. Save another one first.\"}");
    node_cfg_t c = s_existing;
    memset(&c.net[slot], 0, sizeof c.net[slot]);
    if (cfg_save(&c) != ESP_OK)
        return send_json(r, "{\"ok\":false,\"msg\":\"The board couldn't save that. Try again.\"}");
    ESP_LOGI(TAG, "forgot the %s network", SLOT_NAME[slot]);
    s_existing = c;
    return send_json(r, "{\"ok\":true}");
}

/* Anything else (phone OS connectivity checks included) lands on the
 * portal. iOS needs a body, not just the redirect, to detect it. */
static esp_err_t h_404(httpd_req_t *r, httpd_err_code_t err)
{
    httpd_resp_set_status(r, "302 Found");
    httpd_resp_set_hdr(r, "Location", "http://" SETUP_AP_IP "/");
    return httpd_resp_sendstr(r, "DroneAware setup");
}

static void start_http(void)
{
    httpd_handle_t s = NULL;
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.lru_purge_enable = true;
    cfg.stack_size = 8192;
    if (httpd_start(&s, &cfg) != ESP_OK) {
        ESP_LOGE(TAG, "HTTP server failed to start");
        return;
    }
    const httpd_uri_t uris[] = {
        { .uri = "/",       .method = HTTP_GET,  .handler = h_root },
        { .uri = "/scan",   .method = HTTP_GET,  .handler = h_scan },
        { .uri = "/agreement", .method = HTTP_GET, .handler = h_agreement },
        { .uri = "/status", .method = HTTP_GET,  .handler = h_status },
        { .uri = "/setup",  .method = HTTP_POST, .handler = h_setup },
        { .uri = "/forget", .method = HTTP_POST, .handler = h_forget },
    };
    for (size_t i = 0; i < sizeof uris / sizeof uris[0]; i++) httpd_register_uri_handler(s, &uris[i]);
    httpd_register_err_handler(s, HTTPD_404_NOT_FOUND, h_404);
}

/* DHCP option 114 tells newer phones where the portal is directly. */
static void announce_portal(esp_netif_t *ap)
{
    static char uri[32];
    esp_netif_ip_info_t ip = { 0 };
    ip.ip.addr = ipaddr_addr(SETUP_AP_IP);
    ip.gw = ip.ip;
    ip.netmask.addr = ipaddr_addr(SETUP_AP_MASK);
    snprintf(uri, sizeof uri, "http://" IPSTR, IP2STR(&ip.ip));
    esp_netif_dhcps_stop(ap);
    if (esp_netif_set_ip_info(ap, &ip) != ESP_OK) ESP_LOGE(TAG, "couldn't set the setup network's address");
    esp_netif_dhcps_option(ap, ESP_NETIF_OP_SET, ESP_NETIF_CAPTIVEPORTAL_URI, uri, strlen(uri));
    esp_netif_dhcps_start(ap);
}

void setup_mode_start(const node_cfg_t *existing, bool retry_old)
{
    led_note_setup(true);
    s_change_only = existing != NULL;
    s_retry_old = retry_old;
    if (existing) s_existing = *existing;
    s_ev = xEventGroupCreate();
    esp_netif_t *ap = esp_netif_create_default_wifi_ap();
    esp_netif_t *sta = esp_netif_create_default_wifi_sta();
    s_ap_netif = ap;
    s_sta_netif = sta;
    esp_netif_set_hostname(sta, g_node_id);

    wifi_init_config_t wc = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&wc));
    esp_wifi_set_storage(WIFI_STORAGE_RAM);
    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_event, NULL);

    /* Scan before the setup network exists, so it never has to leave its
     * channel while a phone is on it. */
    esp_wifi_set_mode(WIFI_MODE_STA);
    ESP_ERROR_CHECK(esp_wifi_start());
#if SOC_WIFI_SUPPORT_5G
    esp_wifi_set_band_mode(WIFI_BAND_MODE_AUTO);
#endif
    do_scan();

    uint8_t m[6];
    esp_read_mac(m, ESP_MAC_WIFI_STA);
    wifi_config_t a = { 0 };
    int l = snprintf((char *)a.ap.ssid, sizeof a.ap.ssid, "DroneAware-Setup-%02X%02X", m[4], m[5]);
    a.ap.ssid_len = l;
    a.ap.channel = 1;
    a.ap.authmode = WIFI_AUTH_OPEN;
    a.ap.max_connection = 4;
    esp_wifi_set_mode(WIFI_MODE_APSTA);
    esp_wifi_set_config(WIFI_IF_AP, &a);

    announce_portal(ap);
    dns_server_config_t dns = DNS_SERVER_CONFIG_SINGLE("*", "WIFI_AP_DEF");
    start_dns_server(&dns);
    start_http();
    xTaskCreate(worker_task, "enroll", 8192, NULL, 5, &s_worker);
    if (s_change_only) xTaskCreate(change_watch_task, "wifi_change", 4096, NULL, 4, NULL);
    set_state(ST_IDLE, "Ready.");
    ESP_LOGI(TAG, "setup network \"%s\" is up (%s); join it from a phone", (char *)a.ap.ssid,
             !s_change_only ? "new node" : s_retry_old ? "Wi-Fi change; also retrying the saved network"
                                                       : "Wi-Fi change, opened by BOOT press");
}
