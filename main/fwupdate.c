/*
 * Firmware updates over the internet, for the board that joins Wi-Fi (board A,
 * or a single board). Board B never needs this: board A passes its own
 * firmware on over the link once it is running it.
 *
 * Where: firmware/ota.json beside the install page, on the primary host and
 * then the fallback (different registrars: see node.h). It names the release,
 * its build, the firmware file with its size and SHA-256, and the fingerprint
 * of the key that signed it. "enabled": false keeps a release on the page for
 * USB installs without sending it to boards.
 *
 * Whether: only while the node's owner has turned automatic updates on in My
 * Nodes. The server says so in every heartbeat reply ("auto_update": true);
 * a 2xx reply without it means off, and no reply keeps the last answer. The
 * answer is kept in memory only, so every start, a USB reinstall included,
 * begins with updates off until the first heartbeat reply. While off, the
 * check still reads ota.json, to report that a newer version exists, but
 * never downloads.
 *
 * When: a few minutes after start, then every 6 hours, each board at its own
 * random moment so the fleet doesn't download at once. A heartbeat reply with
 * "firmware_check": true (obeyed only while updates are on), or the console,
 * asks for a check now.
 *
 * Which: only a NEWER version than the one running, never the same or older,
 * and never a build this board already had to give up on. The image must be
 * signed with the same key as the running firmware: esp_ota_end checks the
 * signature (CONFIG_SECURE_SIGNED_ON_UPDATE_NO_SECURE_BOOT), so a host serving
 * anything else can't get it installed.
 *
 * How: uploads stop and their connection closes for the few seconds of the
 * download (it needs the memory); BLE capture pauses. The new firmware starts
 * on trial and is kept at its first successful heartbeat. If none succeeds
 * within 10 minutes it goes back to the previous firmware and remembers this
 * build as bad, so it isn't fetched again.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_image_format.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "nvs.h"
#include "psa/crypto.h"

#include "node.h"

#define FIRST_CHECK_US   (3LL * 60 * 1000000)       /* plus up to 2 minutes of jitter */
#define CHECK_EVERY_US   (6LL * 3600 * 1000000)     /* plus up to 30 minutes of jitter */
#define RETRY_FAIL_US    (30LL * 60 * 1000000)      /* after a download that failed */
#define TRIAL_US         (10LL * 60 * 1000000)
#define CHUNK            2048

static const char *FW_HOSTS[2] = { FW_PRIMARY, FW_FALLBACK };

static int64_t s_next_check;
static int64_t s_trial_until;          /* 0 unless the running firmware is on trial */
static char    s_test_base[96];        /* console: a bench host for this boot only */
static char    s_state[96] = "automatic updates off";
static bool    s_auto;                 /* the owner's choice, from the last heartbeat reply */

typedef struct {
    char version[24], build[12], path[64], sha256[65], key_digest[65];
    long size;
    int enabled;
} release_t;

/* ---- Small helpers ------------------------------------------------------- */

static long json_long(const char *json, const char *key)
{
    char pat[40];
    snprintf(pat, sizeof pat, "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p || !(p = strchr(p + strlen(pat), ':'))) return -1;
    return strtol(p + 1, NULL, 10);
}

/* "c5node-1.2.3" -> 1002003; -1 if it isn't one. */
static long version_num(const char *v)
{
    unsigned a, b, c;
    if (sscanf(v, "c5node-%u.%u.%u", &a, &b, &c) != 3 || a > 999 || b > 999 || c > 999) return -1;
    return a * 1000000L + b * 1000L + c;
}

static void set_state(const char *fmt, const char *arg)
{
    snprintf(s_state, sizeof s_state, fmt, arg);
}

static void nvs_str(const char *key, char *out, size_t n)
{
    out[0] = 0;
    nvs_handle_t h;
    if (nvs_open("da", NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_str(h, key, out, &n) != ESP_OK) out[0] = 0;
        nvs_close(h);
    }
}

static void nvs_put(const char *key, const char *val)
{
    nvs_handle_t h;
    if (nvs_open("da", NVS_READWRITE, &h) != ESP_OK) return;
    if (val) nvs_set_str(h, key, val);
    else nvs_erase_key(h, key);
    nvs_commit(h);
    nvs_close(h);
}

/* Builds this board installed and had to give up on, newest first, as
 * "aaaaaaaa,bbbbbbbb,...": the last BAD_MAX. One name used to be kept, so a
 * second bad build made the board forget the first (bench, 2026-11-08). */
#define BAD_MAX 4

static bool bad_has(const char *build)
{
    char list[BAD_MAX * 9 + 4];
    nvs_str("otabad", list, sizeof list);
    size_t n = strlen(build);
    for (const char *p = list; n && *p; ) {
        const char *e = strchr(p, ',');
        size_t l = e ? (size_t)(e - p) : strlen(p);
        if (l == n && !strncmp(p, build, n)) return true;
        if (!e) break;
        p = e + 1;
    }
    return false;
}

static void bad_add(const char *build)
{
    if (!build[0] || bad_has(build)) return;
    char old[BAD_MAX * 9 + 4], list[BAD_MAX * 9 + 4];
    nvs_str("otabad", old, sizeof old);
    int kept = 1;
    strlcpy(list, build, sizeof list);
    for (char *p = old; *p && kept < BAD_MAX; kept++) {
        char *e = strchr(p, ',');
        if (e) *e = 0;
        strlcat(list, ",", sizeof list);
        strlcat(list, p, sizeof list);
        if (!e) break;
        p = e + 1;
    }
    nvs_put("otabad", list);
}

/* The fingerprint of the key that signed the running firmware: SHA-256 of the
 * key fields of the first signature block, after the image at a 4 KB boundary.
 * The same number the install page and ota.json carry. */
static bool running_key_digest(char out[65])
{
    const esp_partition_t *run = esp_ota_get_running_partition();
    esp_partition_pos_t pos = { .offset = run->address, .size = run->size };
    esp_image_metadata_t md;
    if (esp_image_get_metadata(&pos, &md) != ESP_OK) return false;
    uint32_t sig = (md.image_len + 4095) & ~4095u;
    static uint8_t blk[1216];
    if (sig + 4096 > run->size || esp_partition_read(run, sig, blk, sizeof blk) != ESP_OK || blk[0] != 0xE7)
        return false;
    uint8_t d[32];
    size_t dl;
    if (psa_crypto_init() != PSA_SUCCESS ||
        psa_hash_compute(PSA_ALG_SHA_256, blk + 36, 776, d, sizeof d, &dl) != PSA_SUCCESS)
        return false;
    for (int i = 0; i < 32; i++) sprintf(out + 2 * i, "%02x", d[i]);
    return true;
}

/* ---- Fetching ------------------------------------------------------------ */

/* GET a small file into buf. Returns the HTTP status, or -1 with no answer. */
static int get_small(const char *url, char *buf, size_t n)
{
    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = 10000,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .user_agent = "DroneAware-C5/" FW_VERSION,
    };
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) return -1;
    int st = -1;
    buf[0] = 0;
    if (esp_http_client_open(c, 0) == ESP_OK && esp_http_client_fetch_headers(c) >= 0) {
        st = esp_http_client_get_status_code(c);
        int got = 0, r;
        while (got < (int)n - 1 && (r = esp_http_client_read(c, buf + got, n - 1 - got)) > 0) got += r;
        buf[got] = 0;
    }
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    return st;
}

static bool read_release(const char *base, release_t *r)
{
    char url[160], buf[768];
    snprintf(url, sizeof url, "%s/ota.json", base);
    int st = get_small(url, buf, sizeof buf);
    if (st != 200) {
        ESP_LOGW(TAG, "update check: %s answered %d", url, st);
        return false;
    }
    memset(r, 0, sizeof *r);
    r->size = json_long(buf, "size");
    r->enabled = json_get_bool(buf, "enabled");
    return json_get_str(buf, "version", r->version, sizeof r->version) &&
           json_get_str(buf, "build", r->build, sizeof r->build) &&
           json_get_str(buf, "path", r->path, sizeof r->path) &&
           json_get_str(buf, "sha256", r->sha256, sizeof r->sha256) &&
           json_get_str(buf, "key_digest", r->key_digest, sizeof r->key_digest) &&
           r->size > 0 && !strchr(r->path, '?') && !strstr(r->path, "..");
}

/* Stream the image into the spare slot, hashing as it goes. On success the
 * slot is checked (including the signature) and set to boot next. */
/* Why the last download stopped, for fw_update: how far it got and the
 * error, so My Nodes shows more than "the download stopped". */
static char s_stop[72];

/* One piece of the file, bytes [off, off+len), on a connection of its own.
 * Adds what arrived to *done, hashed and written, even when it stops early:
 * the next piece carries on from there. Returns NULL, or why it can't go on
 * at all; an early stop returns NULL with *done < len. */
static const char *fetch_piece(const char *url, long off, long len, uint8_t *buf,
                               psa_hash_operation_t *hash, esp_ota_handle_t oh, long *done)
{
    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = 15000,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .user_agent = "DroneAware-C5/" FW_VERSION,
        .buffer_size = 2048,
    };
    char range[48];
    const char *fail = NULL;
    *done = 0;
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) { snprintf(s_stop, sizeof s_stop, "out of memory at %ld", off); return NULL; }
    snprintf(range, sizeof range, "bytes=%ld-%ld", off, off + len - 1);
    esp_http_client_set_header(c, "Range", range);
    if (esp_http_client_open(c, 0) != ESP_OK || esp_http_client_fetch_headers(c) < 0) {
        int code = 0, flags = 0;
        esp_err_t e = esp_http_client_get_and_clear_last_tls_error(c, &code, &flags);
        snprintf(s_stop, sizeof s_stop, "couldn't connect at %ld (0x%x, -0x%04x)", off, (unsigned)e, (unsigned)-code);
        goto out;
    }
    int st = esp_http_client_get_status_code(c);
    /* 206 is the piece. A host that ignores Range answers 200 with the whole
     * file, which is only usable from the start. */
    if (st != 206 && !(st == 200 && off == 0)) {
        fail = st == 404 ? "the firmware file isn't there" : "the firmware host refused the download";
        goto out;
    }
    while (*done < len) {
        int n = esp_http_client_read(c, (char *)buf, len - *done < CHUNK ? len - *done : CHUNK);
        if (n <= 0) {
            int code = 0, flags = 0;
            esp_http_client_get_and_clear_last_tls_error(c, &code, &flags);
            snprintf(s_stop, sizeof s_stop, "stopped at %ld (read %d, -0x%04x, %lu free)", off + *done, n,
                     (unsigned)-code, (unsigned long)esp_get_free_heap_size());
            break;
        }
        psa_hash_update(hash, buf, n);
        if (esp_ota_write(oh, buf, n) != ESP_OK) { fail = "couldn't write the spare slot"; break; }
        *done += n;
    }
out:
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    return fail;
}

/* The file comes in pieces, each on a new connection. A TLS server sends
 * small records at the start of a connection and full 16 KB ones later
 * (through Cloudflare: from about 222 KB in), and this board can't spare the
 * 16.7 KB a full record takes to receive: on 0.9.5 every download from the
 * production hosts stopped there (2026-11-24, "alloc(16749 bytes) failed").
 * A piece of 128 KB never gets that far. If a piece stops anyway, the next
 * ones are half the size, and the upload buffer's memory is lent to the
 * download until it ends. */
#define PIECE_MAX   (128 * 1024)
#define PIECE_MIN   (16 * 1024)
#define MAX_STOPS   6

static const char *download(const char *base, const release_t *r)
{
    const esp_partition_t *slot = esp_ota_get_next_update_partition(NULL);
    if (!slot) return "no spare firmware slot";
    if (r->size > (long)slot->size) return "the new firmware is too big for this board";

    char url[192];
    snprintf(url, sizeof url, "%s/%s", base, r->path);
    uint8_t *buf = malloc(CHUNK);
    psa_hash_operation_t hash = PSA_HASH_OPERATION_INIT;
    esp_ota_handle_t oh = 0;
    bool begun = false, parked = false;
    const char *fail = NULL;
    long got = 0, piece = PIECE_MAX;
    int stops = 0, pieces = 0;
    s_stop[0] = 0;

    if (!buf) { fail = "out of memory"; goto out; }
    if (psa_crypto_init() != PSA_SUCCESS || psa_hash_setup(&hash, PSA_ALG_SHA_256) != PSA_SUCCESS) {
        fail = "couldn't start the checksum";
        goto out;
    }
    if (esp_ota_begin(slot, OTA_WITH_SEQUENTIAL_WRITES, &oh) != ESP_OK) { fail = "couldn't prepare the spare slot"; goto out; }
    begun = true;
    int64_t t0 = esp_timer_get_time();
    while (got < r->size) {
        long want = r->size - got < piece ? r->size - got : piece, done = 0;
        fail = fetch_piece(url, got, want, buf, &hash, oh, &done);
        got += done;
        pieces++;
        if (fail) goto out;
        if (done == want) continue;
        ESP_LOGW(TAG, "update: %s; %d of %d tries left", s_stop, MAX_STOPS - stops - 1, MAX_STOPS);
        if (++stops >= MAX_STOPS) { fail = s_stop; goto out; }
        if (piece > PIECE_MIN) piece /= 2;
        if (!parked) parked = uplink_batch_park();
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    uint8_t d[32];
    size_t dl;
    char hex[65];
    if (psa_hash_finish(&hash, d, sizeof d, &dl) != PSA_SUCCESS) { fail = "couldn't finish the checksum"; goto out; }
    for (int i = 0; i < 32; i++) sprintf(hex + 2 * i, "%02x", d[i]);
    if (strcmp(hex, r->sha256)) { fail = "the download doesn't match its checksum"; goto out; }
    begun = false;                                   /* esp_ota_end frees the handle either way */
    esp_err_t e = esp_ota_end(oh);
    if (e == ESP_ERR_OTA_VALIDATE_FAILED) { fail = "the firmware's signature or image check failed"; goto out; }
    if (e != ESP_OK) { fail = "couldn't finish writing the firmware"; goto out; }
    if (esp_ota_set_boot_partition(slot) != ESP_OK) { fail = "couldn't switch to the new slot"; goto out; }
    ESP_LOGI(TAG, "update: %ld bytes in %.1f s into %s, in %d pieces (%d stops), checked", got,
             (esp_timer_get_time() - t0) / 1e6, slot->label, pieces, stops);
out:
    if (begun) esp_ota_abort(oh);
    psa_hash_abort(&hash);
    free(buf);
    if (parked && fail) uplink_batch_unpark();       /* on success the board restarts */
    return fail;
}

/* ---- Public -------------------------------------------------------------- */

void fwupdate_init(void)
{
    s_next_check = esp_timer_get_time() + FIRST_CHECK_US + esp_random() % (2 * 60 * 1000000);
    /* An update was installed and this isn't it: the new firmware never got
     * as far as keeping itself (it crashed, or never reached the server, and
     * this one came back). Don't fetch that build again. */
    char tried[12];
    nvs_str("otatry", tried, sizeof tried);
    if (tried[0] && strcmp(tried, fw_build())) {
        ESP_LOGE(TAG, "update to build %s was rolled back; staying on %s and not trying it again", tried, FW_VERSION);
        bad_add(tried);
        nvs_put("otatry", NULL);
        set_state("rolled back from build %s", tried);
    }
    esp_ota_img_states_t st;
    if (esp_ota_get_state_partition(esp_ota_get_running_partition(), &st) == ESP_OK &&
        st == ESP_OTA_IMG_PENDING_VERIFY) {
        s_trial_until = esp_timer_get_time() + TRIAL_US;
        set_state("on trial: %s", FW_VERSION);
        ESP_LOGW(TAG, "%s is on trial: kept at the first heartbeat the server answers, otherwise the "
                 "previous firmware comes back in 10 minutes", FW_VERSION);
    }
}

bool fwupdate_on_trial(void) { return s_trial_until != 0; }

void fwupdate_server_ok(void)
{
    if (!s_trial_until) return;
    s_trial_until = 0;
    esp_ota_mark_app_valid_cancel_rollback();
    nvs_put("otatry", NULL);
    set_state("updated to %s", FW_VERSION);
    ESP_LOGI(TAG, "the server answered: keeping %s", FW_VERSION);
}

void fwupdate_tick(void)
{
    if (!s_trial_until || esp_timer_get_time() < s_trial_until) return;
    /* Remember the build that failed, so the old firmware doesn't fetch it again. */
    bad_add(fw_build());
    ESP_LOGE(TAG, "%s never reached the server; going back to the previous firmware", FW_VERSION);
    vTaskDelay(pdMS_TO_TICKS(200));
    esp_ota_mark_app_invalid_rollback_and_reboot();
}

void fwupdate_check_soon(void) { s_next_check = 0; }

/* From each 2xx heartbeat reply. Nothing is downloading meanwhile: replies
 * and downloads share the uplink task. */
void fwupdate_set_auto(bool on)
{
    if (on == s_auto) return;
    s_auto = on;
    ESP_LOGI(TAG, "automatic updates %s (owner's setting)", on ? "on" : "off");
    /* Just turned on in My Nodes: look within minutes, not at the next 6-hour check. */
    int64_t soon = esp_timer_get_time() + FIRST_CHECK_US + esp_random() % (2 * 60 * 1000000LL);
    if (on && s_next_check > soon) s_next_check = soon;
    set_state("%s", on ? "not checked yet" : "automatic updates off");
}

bool fwupdate_auto(void) { return s_auto; }

/* "c5node-0.9.5" -> "0.9.5", for what My Nodes shows. */
static const char *short_ver(const char *v)
{
    return strncmp(v, "c5node-", 7) ? v : v + 7;
}

bool fwupdate_due(void) { return !s_trial_until && esp_timer_get_time() >= s_next_check; }

void fwupdate_set_test_host(const char *base)
{
    strlcpy(s_test_base, base, sizeof s_test_base);
    size_t l = strlen(s_test_base);
    if (l && s_test_base[l - 1] == '/') s_test_base[l - 1] = 0;
    s_next_check = 0;
}

const char *fwupdate_state(void) { return s_state; }

/* Called by the uplink when connected and fwupdate_due(). Returns only when
 * there is nothing to install or the install failed; success restarts. */
void fwupdate_run(void)
{
    s_next_check = esp_timer_get_time() + CHECK_EVERY_US + esp_random() % (30 * 60 * 1000000LL);

    char mine[65];
    if (!running_key_digest(mine)) {
        set_state("%s", "off: this firmware isn't signed");
        return;
    }

    /* Free the upload connection's memory for this; the next upload reconnects. */
    api_close();
    release_t r;
    const char *base = NULL;
    int nhosts = s_test_base[0] ? 1 : 2;
    for (int i = 0; i < nhosts && !base; i++) {
        const char *b = s_test_base[0] ? s_test_base : FW_HOSTS[i];
        if (read_release(b, &r)) base = b;
    }
    if (!base) {
        set_state("%s", s_auto ? "check failed: no firmware host answered" : "automatic updates off");
        return;
    }
    long have = version_num(FW_VERSION), offered = version_num(r.version);
    bool newer = r.enabled != 0 && offered > have;
    if (!s_auto) {
        /* Off: report what exists, install nothing. */
        if (newer) set_state("automatic updates off; %s available", short_ver(r.version));
        else set_state("%s", "automatic updates off");
        return;
    }
    if (!newer) { set_state("up to date (%s)", short_ver(FW_VERSION)); return; }
    if (bad_has(r.build)) { set_state("skipping %s: it failed on this board", short_ver(r.version)); return; }
    if (strcmp(r.key_digest, mine)) {
        set_state("skipping %s: signed with a different key", short_ver(r.version));
        ESP_LOGW(TAG, "update: %s is signed with key %.16s..., this firmware with %.16s...; not installing",
                 r.version, r.key_digest, mine);
        return;
    }

    ESP_LOGI(TAG, "update: %s (build %s) offered, this board runs %s; downloading from %s",
             r.version, r.build, FW_VERSION, base);
    set_state("downloading %s", short_ver(r.version));
    capture_pause();
    nvs_put("otatry", r.build);
    const char *fail = download(base, &r);
    if (!fail) {
        ESP_LOGI(TAG, "update: restarting into %s", r.version);
        vTaskDelay(pdMS_TO_TICKS(300));
        esp_restart();
    }
    nvs_put("otatry", NULL);
    capture_run();
    char why[112];
    snprintf(why, sizeof why, "%.20s failed: %s", short_ver(r.version), fail);
    set_state("%s", why);
    ESP_LOGE(TAG, "update: %s", why);
    s_next_check = esp_timer_get_time() + RETRY_FAIL_US;
}
