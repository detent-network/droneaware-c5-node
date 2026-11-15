/*
 * DroneAware API client: HTTPS POST with primary/fallback hosts, plus the
 * two JSON helpers the node needs (there is no JSON component in IDF v6).
 *
 * Failover follows the Pi feeders (v1.6.1.1): only a transport failure
 * counts, never an HTTP status, because a 4xx/5xx means the server answered.
 * A connection that opened and then failed doesn't count either, nor does
 * running out of memory for TLS: both falsely moved a board to the fallback
 * on 2026-11-06 while the primary was healthy.
 * Three in a row move to the other host; after six hours on the fallback
 * the next request tries the primary again.
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_tls.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "node.h"

#define FAILOVER_AFTER    3
#define FAILBACK_AFTER_US (6LL * 3600 * 1000000)

static const char *HOSTS[2] = { API_PRIMARY, API_FALLBACK };

/* One client for API calls, kept for the life of the process. A full TLS
 * handshake costs the board about 2 s, and every second spent uploading is a
 * second not listening. Requests within a phase share the open connection;
 * across phases (the board leaves the network to scan) the client keeps the
 * TLS session ticket, so the next connect resumes instead of starting over. */
static esp_http_client_handle_t s_conn;
static const char *s_conn_base;
static bool s_conn_open;
static int     s_host;
static int     s_fail_streak;
static int64_t s_switched_us;
static bool    s_local_fail;       /* the last failure says nothing about the host */
static char    s_why[2][64];       /* why each host last gave no answer, for people */

const char *api_base(void) { return HOSTS[s_host]; }

const char *api_failure(int host) { return s_why[host & 1][0] ? s_why[host & 1] : "no answer"; }

/* What went wrong opening a connection, in words: the setup page shows it,
 * so a tester can tell a DNS problem from a refused or failed connection. */
static void describe_failure(esp_http_client_handle_t c, esp_err_t e, int tls_code, int tls_flags,
                             char *out, size_t n)
{
    int err = esp_http_client_get_errno(c);
    switch (e) {
    case ESP_ERR_ESP_TLS_CANNOT_RESOLVE_HOSTNAME:
        snprintf(out, n, "address lookup (DNS) failed");
        break;
    case ESP_ERR_ESP_TLS_CONNECTION_TIMEOUT:
        snprintf(out, n, "connection timed out");
        break;
    case ESP_ERR_ESP_TLS_FAILED_CONNECT_TO_HOST:
        if (err == ECONNRESET || err == ECONNREFUSED) snprintf(out, n, "connection refused");
        else if (err == EHOSTUNREACH || err == ENETUNREACH) snprintf(out, n, "no route to the server");
        else snprintf(out, n, "couldn't connect (error %d)", err);
        break;
    case ESP_ERR_MBEDTLS_SSL_SETUP_FAILED:
        snprintf(out, n, "out of memory for a secure connection");
        break;
    case ESP_ERR_MBEDTLS_SSL_HANDSHAKE_FAILED:
        if (tls_flags) snprintf(out, n, "server certificate not trusted (flags 0x%x)", tls_flags);
        else snprintf(out, n, "secure connection failed (-0x%04x)", -tls_code);
        break;
    default:
        snprintf(out, n, "couldn't connect (%s)", esp_err_to_name(e));
        break;
    }
}

static void use_host(int h)
{
    if (h != s_host) ESP_LOGW(TAG, "API host now %s", HOSTS[h]);
    s_host = h;
    s_fail_streak = 0;
    s_switched_us = esp_timer_get_time();
}

int http_post_url(const char *url, const char *json, const char *token,
                  const char *idem_key, char *resp, size_t resp_len)
{
    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = 6000,         /* every second waiting is a second off the air */
        .crt_bundle_attach = esp_crt_bundle_attach,
        .user_agent = "DroneAware-C5/" FW_VERSION,
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) return -1;
    esp_http_client_set_header(c, "Content-Type", "application/json");
    if (token) esp_http_client_set_header(c, "X-Node-Token", token);
    if (idem_key) esp_http_client_set_header(c, "Idempotency-Key", idem_key);

    int status = -1;
    int len = strlen(json);
    if (resp && resp_len) resp[0] = 0;
    if (esp_http_client_open(c, len) == ESP_OK &&
        esp_http_client_write(c, json, len) == len &&
        esp_http_client_fetch_headers(c) >= 0) {
        status = esp_http_client_get_status_code(c);
        if (resp && resp_len > 1) {
            int got = 0, r;
            while (got < (int)resp_len - 1 &&
                   (r = esp_http_client_read(c, resp + got, resp_len - 1 - got)) > 0)
                got += r;
            resp[got] = 0;
        }
    }
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    return status > 0 ? status : -1;
}

void api_close(void)
{
    if (s_conn) esp_http_client_cleanup(s_conn);
    s_conn = NULL;
    s_conn_base = NULL;
    s_conn_open = false;
}

void api_disconnect(void)
{
    if (s_conn) esp_http_client_close(s_conn);
    s_conn_open = false;
}

static int keepalive_request(const char *url, const char *json, const char *token,
                             const char *idem_key, char *resp, size_t resp_len)
{
    esp_http_client_handle_t c = s_conn;
    esp_http_client_set_url(c, url);
    esp_http_client_set_method(c, HTTP_METHOD_POST);
    esp_http_client_set_header(c, "Content-Type", "application/json");
    if (token) esp_http_client_set_header(c, "X-Node-Token", token);
    else esp_http_client_delete_header(c, "X-Node-Token");
    if (idem_key) esp_http_client_set_header(c, "Idempotency-Key", idem_key);
    else esp_http_client_delete_header(c, "Idempotency-Key");

    int len = strlen(json);
    if (resp && resp_len) resp[0] = 0;
    bool was_open = s_conn_open;
    int64_t t0 = esp_timer_get_time();
    if (esp_http_client_open(c, len) != ESP_OK) {
        /* Out of memory setting up TLS is this board's problem, not the host's. */
        int code = 0, flags = 0;
        esp_err_t e = esp_http_client_get_and_clear_last_tls_error(c, &code, &flags);
        s_local_fail = e == ESP_ERR_MBEDTLS_SSL_SETUP_FAILED;
        describe_failure(c, e, code, flags, s_why[s_conn_base == HOSTS[1]], sizeof s_why[0]);
        return -1;
    }
    int64_t t1 = esp_timer_get_time();
    if (esp_http_client_write(c, json, len) != len || esp_http_client_fetch_headers(c) < 0) {
        s_local_fail = true;        /* the host accepted us, so it isn't down */
        snprintf(s_why[s_conn_base == HOSTS[1]], sizeof s_why[0], "connection dropped after connecting");
        return -1;
    }
    ESP_LOGI(TAG, "api: %s %lld ms, server reply %lld ms",
             was_open ? "connection already open," : "connect + TLS",
             (t1 - t0) / 1000, (esp_timer_get_time() - t1) / 1000);
    int status = esp_http_client_get_status_code(c);
    if (resp && resp_len > 1) {
        int got = 0, r;
        while (got < (int)resp_len - 1 &&
               (r = esp_http_client_read(c, resp + got, resp_len - 1 - got)) > 0)
            got += r;
        resp[got] = 0;
    }
    esp_http_client_flush_response(c, NULL);   /* leave the connection ready for the next one */
    return status > 0 ? status : -1;
}

static int post_once(const char *base, const char *path, const char *json,
                     const char *token, const char *idem_key, char *resp, size_t resp_len)
{
    char url[160];
    snprintf(url, sizeof url, "%s%s", base, path);
    s_why[base == HOSTS[1]][0] = 0;
    if (s_conn && s_conn_base != base) api_close();
    bool was_open = s_conn_open;
    if (!s_conn) {
        esp_http_client_config_t cfg = {
            .url = url,
            .timeout_ms = 10000,
            .crt_bundle_attach = esp_crt_bundle_attach,
            .user_agent = "DroneAware-C5/" FW_VERSION,
            .keep_alive_enable = true,
            .save_client_session = true,
        };
        if (!(s_conn = esp_http_client_init(&cfg))) return -1;
        s_conn_base = base;
    }
    int st = keepalive_request(url, json, token, idem_key, resp, resp_len);
    if (st > 0) {
        s_conn_open = true;
        return st;
    }
    api_close();
    /* Only an idle connection the server may have dropped earns a second
     * try. A failed connect doesn't: during an outage that would double the
     * time the board spends off the air. */
    if (was_open) {
        ESP_LOGI(TAG, "kept-alive connection was closed by the server; reconnecting");
        return post_once(base, path, json, token, idem_key, resp, resp_len);
    }
    return -1;
}

static int api_post_x(const char *path, const char *json, const char *token, const char *idem_key,
                      char *resp, size_t resp_len, bool try_both)
{
    if (s_host == 1 && esp_timer_get_time() - s_switched_us > FAILBACK_AFTER_US)
        use_host(0);

    s_local_fail = false;
    int st = post_once(HOSTS[s_host], path, json, token, idem_key, resp, resp_len);
    if (st > 0) {
        s_fail_streak = 0;
        return st;
    }
    ESP_LOGW(TAG, "no answer from %s: %s", HOSTS[s_host], api_failure(s_host));
    if (try_both) {
        int other = !s_host;
        st = post_once(HOSTS[other], path, json, token, idem_key, resp, resp_len);
        if (st > 0) use_host(other);
        else ESP_LOGW(TAG, "no answer from %s: %s", HOSTS[other], api_failure(other));
        return st;
    }
    if (!s_local_fail && ++s_fail_streak >= FAILOVER_AFTER) use_host(!s_host);
    return -1;
}

int api_post(const char *path, const char *json, const char *token,
             char *resp, size_t resp_len, bool try_both)
{
    return api_post_x(path, json, token, NULL, resp, resp_len, try_both);
}

/* Production ingest: same host choice and kept-alive connection as the
 * heartbeat, so a batch never pays for its own TLS handshake. */
int api_ingest(const char *json, const char *token, const char *idem_key, char *resp, size_t resp_len)
{
    return api_post_x("/ingest", json, token, idem_key, resp, resp_len, false);
}

void api_check_hosts(void)
{
    char resp[160];
    for (int h = 0; h < 2; h++) {
        char url[160];
        snprintf(url, sizeof url, "%s/node/heartbeat", HOSTS[h]);
        int st = http_post_url(url, "{\"node_id\":\"tls-check\"}", NULL, NULL, resp, sizeof resp);
        const char *p = resp;
        while (*p == ' ' || *p == '\r' || *p == '\n') p++;
        printf("%-32s %s HTTP %d  %.60s\n", HOSTS[h],
               st < 0 ? "NO ANSWER (DNS, connect or TLS)" : (*p == '{' ? "TLS ok," : "TLS ok, NON-JSON body,"),
               st, resp);
    }
}

/* ---- JSON ---------------------------------------------------------------- */

size_t json_escape(char *dst, size_t n, const char *src)
{
    size_t o = 0;
    for (; *src && o + 7 < n; src++) {
        unsigned char ch = (unsigned char)*src;
        if (ch == '"' || ch == '\\') {
            dst[o++] = '\\';
            dst[o++] = ch;
        } else if (ch < 0x20) {
            o += snprintf(dst + o, n - o, "\\u%04x", ch);
        } else {
            dst[o++] = ch;
        }
    }
    dst[o] = 0;
    return o;
}

int json_get_bool(const char *json, const char *key)
{
    char pat[48];
    snprintf(pat, sizeof pat, "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p) return -1;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p++ != ':') return -1;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (!strncmp(p, "true", 4)) return 1;
    if (!strncmp(p, "false", 5)) return 0;
    return -1;
}

/* Value of a top-level string field. Enough for the enrollment reply;
 * not a general parser. */
bool json_get_str(const char *json, const char *key, char *out, size_t n)
{
    char pat[48];
    snprintf(pat, sizeof pat, "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p) return false;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p++ != ':') return false;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p++ != '"') return false;
    size_t o = 0;
    while (*p && *p != '"' && o + 1 < n) {
        if (*p == '\\' && p[1]) p++;
        out[o++] = *p++;
    }
    out[o] = 0;
    return *p == '"';
}
